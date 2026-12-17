// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The in-window command bar. Styled to match the Windows island bar
// (IslandHost.cs): the canvas colour, CozetteVector 16 pt, flat text buttons
// with a faint hover wash, system-themed flyouts with a hairline border, and a hairline
// under the bar. The commands are the same ones the system menu bar runs
// (mv_chrome_menu takes the MvMenuCmd tags in mv_chrome_bridge.h).
import AppKit
import SwiftUI
import MVChromeBridge

// MVTheme, the chrome's colours and face, is in Theme.swift (docs/design/25).

/// The chrome's one button look: CozetteVector text, no border, a faint wash
/// on hover. `selected` keeps the pressed wash (a chosen tab or preset);
/// `compact` is the panes' tighter padding. Shared by the command bar and
/// the Edit workspace (PR 29) so every chrome button matches.
struct FlatButtonStyle: ButtonStyle {
  var selected = false
  var compact = false

  func makeBody(configuration: Configuration) -> some View {
    FlatButtonBody(configuration: configuration, selected: selected, compact: compact)
  }
  /// The label's horizontal inset: a column of these buttons under text pulls
  /// back by it, so the label's ink lines up with the text above.
  static func inset(compact: Bool = false) -> CGFloat { MVTheme.space(compact ? 8 : 14) }
  private struct FlatButtonBody: View {
    let configuration: Configuration
    let selected: Bool
    let compact: Bool
    @State private var hover = false
    @Environment(\.isEnabled) private var enabled
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    var body: some View {
      configuration.label
        .font(MVTheme.font(compact ? 14 : 16))
        .foregroundStyle(enabled ? MVTheme.title : MVTheme.disabled)
        .padding(.horizontal, FlatButtonStyle.inset(compact: compact)).padding(.vertical, MVTheme.space(compact ? 5 : 7))
        .background(
          RoundedRectangle(cornerRadius: MVTheme.radius(4)).fill(Color.primary.opacity(
            configuration.isPressed || selected ? 0.11 : (hover && enabled ? 0.06 : 0))))
        // The hover wash and a chosen tab ease in and out (docs/design/20
        // "Craft rules": a state a click sets fades, ~150 ms); a press shows at
        // once. Reduce Motion cuts.
        .animation(reduceMotion ? nil : .easeOut(duration: 0.15), value: hover)
        .animation(reduceMotion ? nil : .easeOut(duration: 0.15), value: selected)
        .contentShape(Rectangle())
        .onHover { hover = $0 }
    }
  }
}

private struct FlyoutItem: View {
  let title: String
  var shortcut: String? = nil
  /// The chosen one of a set (View > Show): a checkmark in the shortcut's
  /// column, the icon set's, never a "●" text glyph.
  var checked = false
  var enabled = true
  let action: () -> Void
  var body: some View {
    Button(action: action) {
      HStack(spacing: MVTheme.space(24)) {
        Text(title)
        Spacer(minLength: 0)
        if checked {
          Image(systemName: "checkmark").font(.system(size: 13, weight: .semibold))
            .foregroundStyle(MVTheme.title)
            .accessibilityLabel("Chosen")
        } else if let shortcut {
          Text(shortcut).foregroundStyle(MVTheme.body)
        }
      }
      .frame(maxWidth: .infinity, alignment: .leading)
    }
    .buttonStyle(FlatButtonStyle())
    .disabled(!enabled)
  }
}

/// An About link: a compact flat button at the flyout's 13 pt, so its words
/// line up with the lines above once the column pulls back by its inset.
private struct AboutLink: View {
  let title: String
  let action: () -> Void
  var body: some View {
    Button(action: action) { Text(title).font(MVTheme.font(13)) }
      .buttonStyle(FlatButtonStyle(compact: true))
  }
}

private struct FlyoutRule: View {
  var body: some View {
    Rectangle().fill(MVTheme.hairline).frame(height: 1).padding(.vertical, MVTheme.space(4))
  }
}

/// "Version 0.1.2", from CMake project(VERSION). "Version unknown" if the host
/// was built without one — the same wording as the Windows About flyout.
private func aboutVersionLine() -> String {
  var buf = [CChar](repeating: 0, count: 64)
  guard mv_chrome_app_version(&buf, Int32(buf.count)) else { return "Version unknown" }
  return "Version \(String(cString: buf))"
}

/// Opens a file bundled in Contents/Resources (macpack.py puts LICENSE.txt,
/// NOTICE.txt and THIRD-PARTY.md there); if it is not there — a bare `swift
/// run` — the same file on GitHub. Part of the About flyout, which is the
/// GPLv3 "Appropriate Legal Notices" (docs/design/11).
private func openLegalFile(_ name: String, github: String) {
  if let url = Bundle.main.resourceURL?.appendingPathComponent(name),
     FileManager.default.fileExists(atPath: url.path) {
    NSWorkspace.shared.open(url)
  } else if let url = URL(string: "https://github.com/longtimeno-c/mediaviewer/blob/main/" + github) {
    NSWorkspace.shared.open(url)
  }
}

/// A bar button that opens a system-themed flyout beneath it: its title, or
/// an SF Symbol (`symbol`) with the title as its tooltip and name.
private struct BarFlyout<Content: View>: View {
  let title: String
  var symbol: String? = nil
  @ViewBuilder var content: (_ close: @escaping () -> Void) -> Content
  @State private var shown = false
  var body: some View {
    Button { shown.toggle() } label: {
      if let symbol {
        Image(systemName: symbol).font(.system(size: 13, weight: .semibold))
      } else {
        Text(title)
      }
    }
      .buttonStyle(FlatButtonStyle())
      .help(symbol == nil ? "" : title)
      .accessibilityLabel(title)
      .popover(isPresented: $shown, arrowEdge: .bottom) {
        VStack(alignment: .leading, spacing: 0) { content { shown = false } }
          .padding(MVTheme.space(4))
          .frame(minWidth: 240)
          .background(MVTheme.canvas)
      }
  }
}

/// "Open in Word" (the default app; Return does the same), and a ▾ listing every
/// app that can open the document.
private struct OpenInBarItem: View {
  @ObservedObject private var store = OpenInStore.shared
  var body: some View {
    let first = store.apps.first
    HStack(spacing: 0) {
      Button(first.map { "Open in " + $0.name } ?? "Open in…") { store.open(first) }
        .buttonStyle(FlatButtonStyle())
        .help(first.map { "Open this document in \($0.name) (Return)" } ?? "Open this document in its app (Return)")
        .accessibilityHint("Key Return")
      if store.apps.count > 1 {
        // A chevron from the icon set, not a "▾" text glyph.
        BarFlyout(title: "Open with another app", symbol: "chevron.down") { close in
          ForEach(store.apps) { app in
            FlyoutItem(title: "Open in " + app.name) { close(); store.open(app) }
          }
        }
      }
    }
  }
}

/// View > Show (issue #206), in io::kind_filter order; the cull filters
/// (issue #207: rating and colour label) continue it from `firstCull`.
enum KindFilter {
  static let names = ["all", "photos", "videos", "RAW", "marked"]
  static let firstCull = 5
  static let cullNames = ["picks", "not rejected", "Red", "Yellow", "Green", "Blue", "Purple"]
}

/// commands.h ids the View flyout runs (as their keys would).
enum ViewCommand {
  static let zoomIn: Int32 = 4
  static let zoomOut: Int32 = 5
  static let zoom200: Int32 = 39
  static let zoom400: Int32 = 40
  static let clipping: Int32 = 46
  static let viewModeCycle: Int32 = 237  // #581
}

public struct CommandBarView: View {
  @ObservedObject private var store = FolderStore.shared
  @ObservedObject private var notice = NoticeStore.shared
  @ObservedObject private var edit = EditStore.shared
  /// The store no longer publishes the selection (issue #179); the Open
  /// flyout names the current file.
  @ObservedObject private var selection = FolderStore.shared.current
  @Environment(\.accessibilityReduceMotion) private var reduceMotion

  public init() {}

  private func key(_ name: String) -> String? { SettingsStore.keyLabel(name) }

  public var body: some View {
    let hasFolder = store.itemCount > 0
    let current = (selection.index >= 0 && selection.index < store.names.count)
      ? store.names[selection.index] : nil
    // No .keyboardShortcut here: the router (main_mac.mm) owns the keys; the
    // shortcut column is only a label, read from the live table so a remap shows.
    VStack(spacing: 0) {
      HStack(spacing: 0) {
        // Same order and labels as the Windows bar: Open, View, Edit image /
        // Edit video (PR 29), Settings, About; the folder trail, then `?`, at
        // the far right.
        HStack(spacing: 0) {
          BarFlyout(title: "Open") { close in
            // Back to the start screen: whatever is open closes, and the pinned and
            // recent folders are one click away (owner 2026-11-18). As the Windows Open.
            FlyoutItem(title: "Home") { close(); mv_chrome_menu(kMenuHome) }
            FlyoutRule()
            FlyoutItem(title: "Media…", shortcut: key("Open media…")) { close(); mv_chrome_menu(kMenuOpen) }
            FlyoutItem(title: "Folder…", shortcut: key("Open folder…")) { close(); mv_chrome_menu(kMenuOpenFolder) }
            // docs/plans/albums.md: albums and collections, as the Windows Open.
            FlyoutItem(title: "Collections", shortcut: key("Collections")) { close(); mv_chrome_menu(kMenuCollections) }
            FlyoutItem(title: "Add to album…", shortcut: key("Add to album…"), enabled: hasFolder) {
              close(); mv_chrome_menu(kMenuAddToAlbum)
            }
            FlyoutItem(title: "Album from folder…", shortcut: key("Album from folder…"), enabled: hasFolder) {
              close(); mv_chrome_menu(kMenuAlbumFromFolder)
            }
            // kMenuReveal reveals the file in Finder; it does not open it (issue #187).
            // A Photos library item opens in Photos, selected (issue #412).
            FlyoutItem(title: SettingsStore.displayName(SettingsStore.revealName),
                       shortcut: key("Show in Explorer"), enabled: current != nil) {
              close(); mv_chrome_menu(kMenuReveal)
            }
            // Issue #614: as the Windows bar's Open and File > Print…; native
            // decides between the photo on screen and the marks as a sheet.
            FlyoutRule()
            FlyoutItem(title: "Print…", shortcut: key("Print…"), enabled: hasFolder) {
              close(); mv_chrome_menu(kMenuPrint)
            }
          }
          BarFlyout(title: "View") { close in
            FlyoutItem(title: "Zoom in", shortcut: key("Zoom in")) { close(); mv_chrome_run_command(ViewCommand.zoomIn) }
            FlyoutItem(title: "Zoom out", shortcut: key("Zoom out")) { close(); mv_chrome_run_command(ViewCommand.zoomOut) }
            FlyoutRule()
            FlyoutItem(title: "Fit to window", shortcut: key("Fit")) { close(); mv_chrome_fit() }
            FlyoutItem(title: "50 %") { close(); mv_chrome_zoom_preset(0.5) }
            FlyoutItem(title: "100 %", shortcut: key("Zoom 100 %")) { close(); mv_chrome_one_to_one() }
            FlyoutItem(title: "200 %", shortcut: key("Zoom 200 %")) { close(); mv_chrome_run_command(ViewCommand.zoom200) }
            FlyoutItem(title: "400 %", shortcut: key("Zoom 400 %")) { close(); mv_chrome_run_command(ViewCommand.zoom400) }
            FlyoutRule()
            FlyoutItem(title: "Gallery", shortcut: key("Gallery"), enabled: hasFolder) { close(); mv_chrome_menu(kMenuGallery) }
            FlyoutItem(title: "Full screen", shortcut: key("Fullscreen")) { close(); mv_chrome_menu(kMenuFullscreen) }
            FlyoutItem(title: "Filmstrip", shortcut: key("Filmstrip"), enabled: hasFolder) { close(); mv_chrome_menu(kMenuFilmstrip) }
            FlyoutItem(title: "Page sidebar", shortcut: key("Page sidebar"), enabled: hasFolder) { close(); mv_chrome_menu(kMenuPageSidebar) }
            // docs/plans/edit-refresh.md S1: the right column a step wider or narrower.
            FlyoutItem(title: "Wider side pane", shortcut: key("Wider side pane")) { close(); mv_chrome_menu(kMenuPaneWider) }
            FlyoutItem(title: "Narrower side pane", shortcut: key("Narrower side pane")) { close(); mv_chrome_menu(kMenuPaneNarrower) }
            FlyoutRule()
            // Issue #206: View > Show, as on the Windows bar. The checkmark is
            // the filter native applied, read when the flyout opens.
            let shown = mv_chrome_kind_filter()
            ForEach(Array(KindFilter.names.enumerated()), id: \.offset) { item in
              FlyoutItem(title: "Show " + item.element, checked: shown == Int32(item.offset),
                         enabled: hasFolder || item.offset == 0) {
                close(); _ = mv_chrome_set_kind_filter(Int32(item.offset))
              }
            }
            FlyoutRule()
            // Issue #207: on rating and colour label.
            ForEach(Array(KindFilter.cullNames.enumerated()), id: \.offset) { item in
              let filter = Int32(KindFilter.firstCull + item.offset)
              FlyoutItem(title: "Show " + item.element, checked: shown == filter,
                         enabled: hasFolder) {
                close(); _ = mv_chrome_set_kind_filter(filter)
              }
            }
            FlyoutRule()
            FlyoutItem(title: "Clipping warnings", shortcut: key("Clipping")) { close(); mv_chrome_run_command(ViewCommand.clipping) }
            FlyoutItem(title: "View aids", shortcut: key("View aids")) { close(); mv_chrome_run_command(ViewCommand.viewModeCycle) }
            FlyoutItem(title: "Frame-time overlay", shortcut: key("Frame-time overlay")) { close(); mv_chrome_menu(kMenuOverlay) }
            FlyoutItem(title: "Keyboard shortcuts", shortcut: key("Keyboard shortcuts")) { close(); mv_chrome_menu(kMenuHelp) }
          }
          // PR 29 (docs/design/20): the visible way in to every edit, a bar button like
          // Settings. Return does the same. Shown only over media.
          if edit.showsBarButton {
            Button(edit.open ? "Done" : edit.title) { edit.toggle() }
              .buttonStyle(FlatButtonStyle(selected: edit.open))
              .help(edit.open ? "Close the editor (Return or Esc)"
                              : (edit.isClip ? "Edit video: trim, split, clip tools (Return)"
                                             : "Edit image: crop, rotate, colour, info (Return)"))
              .accessibilityLabel(edit.open ? "Done editing" : edit.title)
              .accessibilityHint("Key Return")
          }
          // A PDF or DOCX has nothing to edit: the same place offers its own apps.
          if edit.document && !edit.open && !edit.galleryVisible {
            OpenInBarItem()
          }
          Button("Settings") { mv_chrome_menu(kMenuSettings) }.buttonStyle(FlatButtonStyle())
          BarFlyout(title: "About") { _ in
            // The Windows flyout's order and type (IslandHost.About.cs): the
            // name at the bar's size, the rest at 13 in the body colour, groups
            // 12 apart, and the links pulled back by their button inset so their
            // words line up with the lines above (docs/design/20 "Craft rules").
            VStack(alignment: .leading, spacing: 0) {
              Text("MediaViewer")
                .font(MVTheme.font())
                .foregroundStyle(MVTheme.title)
              Text(aboutVersionLine())
                .font(MVTheme.font(13).monospacedDigit())
                .foregroundStyle(MVTheme.body)
                .padding(.top, MVTheme.space(4))
              Group {
                Text("Copyright (C) 2026 longtimeno-c")
                  .padding(.top, MVTheme.space(12))
                Text("Licensed under GNU GPL v3 or later")
                  .padding(.top, MVTheme.space(2))
                // CC-BY 4.0 attribution for the Places add-on's place names (docs/design/27).
                Text("Place names from GeoNames (geonames.org), CC BY 4.0. Borders from Natural Earth.")
                  .padding(.top, MVTheme.space(12))
              }
              .font(MVTheme.font(13))
              .foregroundStyle(MVTheme.body)
              .lineSpacing(3)
              .fixedSize(horizontal: false, vertical: true)
              VStack(alignment: .leading, spacing: 0) {
                AboutLink(title: "Licence (GPL-3.0-or-later)") {
                  openLegalFile("LICENSE.txt", github: "LICENSE")
                }
                AboutLink(title: "Notice") {
                  openLegalFile("NOTICE.txt", github: "NOTICE")
                }
                AboutLink(title: "Third-party notices") {
                  openLegalFile("THIRD-PARTY.md", github: "THIRD-PARTY.md")
                }
              }
              .padding(.top, MVTheme.space(8))
              .padding(.leading, -FlatButtonStyle.inset(compact: true))
              Text("Everything works from the keyboard. Press ? for the shortcuts of what you are doing.")
                .font(MVTheme.font(13))
                .foregroundStyle(MVTheme.body)
                .lineSpacing(3)
                .padding(.top, MVTheme.space(12))
                .fixedSize(horizontal: false, vertical: true)
            }
            .padding(MVTheme.space(12))
            .frame(width: 300, alignment: .leading)
          }
        }
        .fixedSize()
        UpdateBarItem()
        // Milestone G: the one-time Import hint and a running import's line.
        AddonBarItems()
        // Milestone H: the indexing pill, only while the AI pack is indexing.
        LocalSearchBarItem()
        // docs/design/25 PR 59: the add-ons' command-bar buttons and status text.
        SlotBarItems()
        Spacer()
        // PR 12: what a rating key or a metadata write just did.
        if let fetch = notice.fetch {
          // An iCloud fetch in flight: the one progress track and its line
          // (docs/design/20 "Craft rules"), not a percentage in the words.
          HStack(spacing: MVTheme.space(8)) {
            ProgressTrack(fraction: fetch)
              .frame(width: 90)
            Text(ProgressWords.line("Downloading from iCloud", fraction: fetch))
              .font(MVTheme.font(13).monospacedDigit())
              .foregroundStyle(MVTheme.body)
              .lineLimit(1)
          }
          .padding(.trailing, MVTheme.space(10))
          .accessibilityElement(children: .ignore)
          .accessibilityLabel("Downloading from iCloud")
          .accessibilityValue(fetch.map { ProgressWords.percent($0) } ?? "In progress")
        } else if !notice.text.isEmpty {
          // One slot: a new notice crossfades over the last in place, and the
          // line fades in and out rather than popping (docs/design/20 "Craft rules").
          Text(notice.text)
            .font(MVTheme.font())
            .foregroundStyle(MVTheme.title)
            .contentTransition(.opacity)
            .padding(.trailing, MVTheme.space(10))
            .lineLimit(1)
            .accessibilityLabel(notice.text)
            .transition(.opacity)
        }
        // What F7 / F8 / Delete will act on (docs/design/16): the marks if any, else
        // the current item. The count rolls in its slot as marks change.
        if store.markedCount > 0 {
          Text("\(store.markedCount) marked")
            .font(MVTheme.font().monospacedDigit())
            .foregroundStyle(MVTheme.body)
            .contentTransition(.numericText())
            .padding(.trailing, MVTheme.space(6))
            .transition(.opacity)
        }
        // The folder trail sits beside `?` rather than in a row of its own, so
        // opening a folder does not push the canvas down.
        if !store.crumbs.isEmpty || store.listTitle != nil {
          PathBar()
          Rectangle().fill(MVTheme.hairline).frame(width: 1, height: 18).padding(.horizontal, MVTheme.space(4))
        }
        Button("?") { mv_chrome_menu(kMenuHelp) }
          .buttonStyle(FlatButtonStyle())
          .help("Keyboard shortcuts  ?")
      }
      .padding(.horizontal, MVTheme.space(6))
      .frame(maxHeight: .infinity)
      .animation(reduceMotion ? nil : .easeOut(duration: 0.15), value: notice.text)
      .animation(reduceMotion ? nil : .easeOut(duration: 0.15), value: store.markedCount)
      Rectangle().fill(MVTheme.hairline).frame(height: 1)
    }
    .frame(maxWidth: .infinity, maxHeight: .infinity)
    .background(ThemeField())
  }
}

/// PR 20 updates (docs/design/13), after About like the Windows bar: quiet text while
/// Sparkle checks or downloads, then the one button that restarts the app for
/// an update. Never a modal; quitting normally installs it too.
private struct UpdateBarItem: View {
  @ObservedObject private var store = FolderStore.shared
  @ObservedObject private var addons = AddonRestart.shared
  @ObservedObject private var restart = RestartNoticeStore.shared

  var body: some View {
    let version = store.updateVersion
    // An add-on update waiting on a restart is an action, so it wins over a
    // quiet check or download of the app; a staged app update restarts both.
    switch addons.pending.isEmpty || store.updatePhase == 3 ? store.updatePhase : -1 {
    case -1:
      Button("Add-on updated — restart") { addons.restart() }
        .buttonStyle(FlatButtonStyle())
        .help(addons.text)
    case 1:
      status("Checking for updates…", help: "Asking GitHub for a newer version.")
    case 2:
      // Sparkle does not report bytes for a silent background download, so the
      // bar is indeterminate here (Windows shows Velopack's percent).
      HStack(spacing: 0) {
        status(version.map { "Downloading update \($0)…" } ?? "Downloading update…",
               help: "Downloading in the background. This does not interrupt anything.")
        ActivityBar(fraction: nil)  // the one progress track (ProgressLine.swift)
          .frame(width: 90)
          .padding(.trailing, MVTheme.space(10))
          .accessibilityLabel("Update download progress")
      }
    case 3 where restart.updateWaiting:
      status(RestartWords.updateWaiting, help: RestartWords.updateWaitingTip(restart.updateWaitingFor))
    case 3:
      Button("Update ready — restart") { restart.restartToUpdateWhenIdle() }
        .buttonStyle(FlatButtonStyle())
        .help(readyHelp(version: version))
    default:
      EmptyView()
    }
  }

  /// The restart button's tooltip, built outside `body` so the type checker
  /// sees plain String statements rather than one long `+` chain.
  private func readyHelp(version: String?) -> String {
    var help: String
    if let version {
      help = "Version \(version) is downloaded. Restart to use it, or it installs when you quit MediaViewer."
    } else {
      help = "A new version is downloaded. Restart to use it, or it installs when you quit MediaViewer."
    }
    if !addons.pending.isEmpty {
      help += " " + addons.text
    }
    // #620: the signed "What's new", up to three short lines.
    if let notes = store.updateNotes {
      help += "\n\nWhat's new\n" + notes
    }
    return help
  }

  private func status(_ text: String, help: String) -> some View {
    // Status, not an action: smaller than the bar's buttons.
    Text(text)
      .font(MVTheme.font(12))
      .foregroundStyle(MVTheme.body)
      .padding(.horizontal, MVTheme.space(10))
      .lineLimit(1)
      .fixedSize()
      .help(help)
      .accessibilityLabel(text)
  }
}

/// The trail from the highest folder reached to the one on screen, in the
/// command bar just left of `?`. Back, Forward, Up and Root are icons outside the scrolling
/// ancestor trail; the current name stays pinned and a long middle becomes an
/// ancestor menu; a search icon ends it. Shown whenever a folder is open,
/// including while a photo is on the canvas.
struct PathBar: View {
  @ObservedObject private var store = FolderStore.shared
  @State private var nameWidth: CGFloat = 0
  private let maxTrailWidth: CGFloat = 300
  private let maxNameWidth: CGFloat = 200

  var body: some View {
    // Milestone H: a result list has no folder trail; its title stands in. Another
    // computer's folder is a folder: the same trail, Back and Forward (PathBarMode).
    switch PathBarMode.of(listTitle: store.listTitle, remoteFolder: store.remoteFolder) {
    case .results(let title): ListTitleBar(title: title)
    case .trail: trail
    }
  }

  @ViewBuilder private var trail: some View {
    let crumbs = store.crumbs
    let shown = display(crumbs)
    HStack(spacing: MVTheme.space(2)) {
      // docs/design/16 "Folder navigation": Finder's Back / Forward.
      PathIcon(symbol: "chevron.backward", enabled: store.canGoBack) { store.goBack() }
        .help("Back to the folder before (⌘[)")
        .accessibilityLabel("Back")
      PathIcon(symbol: "chevron.forward", enabled: store.canGoForward) { store.goForward() }
        .help("Forward (⌘])")
        .accessibilityLabel("Forward")
      PathIcon(symbol: "arrow.up", enabled: store.canGoUp) { store.navigateUp() }
        .help("Open the enclosing folder (⌘↑)")
        .accessibilityLabel("Up one folder")
      PathIcon(symbol: "house", enabled: crumbs.count > 1) { store.openCrumb(0) }
        .help(crumbs.first.map { "Return to browsing root: " + $0.path } ?? "No folder open")
        .accessibilityLabel("Return to browsing root")
      // Issue #444: Share beside Home (ShareMenu.swift).
      BarShareButton()

      // The ancestors at their own width up to a cap; past that they scroll. ViewThatFits,
      // not a measured width: a width measured into a preference never reached this frame
      // (the ancestors stayed at zero width, only the current name showing).
      ViewThatFits(in: .horizontal) {
        trailRow(shown, crumbs)
        ScrollView(.horizontal, showsIndicators: false) {
          trailRow(shown, crumbs)
        }
      }
      .frame(maxWidth: maxTrailWidth)
      .fixedSize(horizontal: true, vertical: false)

      if let current = shown.last {
        // As wide as the name, up to a cap: a bare maxWidth frame took the
        // whole 200 pt for a short name and left the search icon adrift
        // beside nothing (owner report, 2026-09-28).
        Text(current.name)
          .fontWeight(.semibold)
          .foregroundStyle(MVTheme.title)
          .lineLimit(1)
          .truncationMode(.middle)
          .frame(width: min(nameWidth, maxNameWidth), alignment: .leading)
          .background(
            Text(current.name)
              .fontWeight(.semibold)
              .lineLimit(1)
              .fixedSize()
              .hidden()
              .background(GeometryReader { geo in
                Color.clear.preference(key: NameWidthKey.self, value: ceil(geo.size.width))
              })
          )
          .onPreferenceChange(NameWidthKey.self) { nameWidth = $0 }
          .layoutPriority(1)
          .help(crumbs.last?.path ?? current.name)
          .folderDropTarget(crumbs.last?.path ?? "", name: current.name, radius: MVTheme.radius(4), inset: 3)
      }
      PathSearchButton()
      // docs/design/25 PR 59: the add-ons' path-bar icons.
      SlotPathItems()
    }
    .font(MVTheme.font(14))
    .padding(.horizontal, MVTheme.space(6))
  }

  /// The ancestors and their chevrons, each segment taking drops for its folder.
  @ViewBuilder
  private func trailRow(_ shown: [PathPiece], _ crumbs: [Crumb]) -> some View {
    HStack(spacing: MVTheme.space(4)) {
      ForEach(shown.dropLast()) { crumb in
        if crumb.isEllipsis {
          Menu {
            ForEach(crumbs.dropFirst().dropLast(2)) { ancestor in
              Button(ancestor.name) { store.openCrumb(ancestor.index) }
                .help(ancestor.path)
            }
          } label: { Text("…") }
          .menuStyle(.borderlessButton)
          .menuIndicator(.hidden)
          .fixedSize()
          .foregroundStyle(MVTheme.body)
          .help("Open a parent folder")
          .accessibilityLabel("Hidden parent folders")
        } else {
          let path = crumbs.first(where: { $0.index == crumb.index })?.path ?? ""
          Button(crumb.name) { store.openCrumb(crumb.index) }
            .buttonStyle(.borderless)
            .foregroundStyle(MVTheme.body)
            .lineLimit(1)
            .truncationMode(.middle)
            .frame(maxWidth: 120)
            .help(path.isEmpty ? crumb.name : path)
            // Drop files on a segment: they go into that folder.
            .padding(.horizontal, MVTheme.space(2))
            .folderDropTarget(path, name: crumb.name, radius: MVTheme.radius(4), inset: 1)
        }
        Image(systemName: "chevron.right")
          .font(.system(size: 8, weight: .bold))
          .foregroundStyle(MVTheme.body)
      }
    }
    .padding(.leading, MVTheme.space(4))
    .padding(.trailing, MVTheme.space(2))  // the last chevron keeps off the current name
  }

  private func display(_ crumbs: [Crumb]) -> [PathPiece] {
    if crumbs.count <= 4 {
      return crumbs.map {
        PathPiece(id: $0.index, index: $0.index, name: $0.name, isEllipsis: false)
      }
    }
    let n = crumbs.count
    return [
      PathPiece(id: crumbs[0].index, index: crumbs[0].index, name: crumbs[0].name, isEllipsis: false),
      PathPiece(id: -1, index: -1, name: "…", isEllipsis: true),
      PathPiece(id: crumbs[n - 2].index, index: crumbs[n - 2].index, name: crumbs[n - 2].name, isEllipsis: false),
      PathPiece(id: crumbs[n - 1].index, index: crumbs[n - 1].index, name: crumbs[n - 1].name, isEllipsis: false),
    ]
  }
}

/// The path row while search results are open (docs/design/17 "Results are the
/// gallery"): what was searched, how many results, and the way back.
private struct ListTitleBar: View {
  @ObservedObject private var store = FolderStore.shared
  @ObservedObject private var search = LocalSearchStore.shared
  let title: String

  var body: some View {
    HStack(spacing: MVTheme.space(8)) {
      Button { store.closeList() } label: {
        Label("Back to folder", systemImage: "chevron.backward")
      }
      .buttonStyle(.borderless)
      .fixedSize()
      .foregroundStyle(MVTheme.title)
      .help("Close the results and return to the folder (Esc)")
      Rectangle().fill(MVTheme.hairline).frame(width: 1, height: 16).padding(.horizontal, MVTheme.space(4))
      // The ⌘F panel again in one click (Local search loaded); else a plain glyph.
      if search.searchAvailable {
        PathSearchButton()
      } else {
        Image(systemName: "magnifyingglass").foregroundStyle(MVTheme.body)
      }
      // "Search: <query>", the Windows breadcrumb's wording.
      Text(title.isEmpty ? "Search results" : "Search: " + title)
        .font(MVTheme.font(14))
        .fontWeight(.semibold)
        .foregroundStyle(MVTheme.title)
        .lineLimit(1)
        .truncationMode(.tail)
        .layoutPriority(1)
      Text(store.itemCount == 1 ? "1 result" : "\(store.itemCount) results")
        .font(MVTheme.font(13))
        .foregroundStyle(MVTheme.body)
        .contentTransition(.numericText())
      // docs/design/25 PR 59: what the other Local search providers matched.
      SlotLocalMore(title: title)
      Spacer(minLength: 0)
    }
    .font(MVTheme.font(14))
    .padding(.horizontal, MVTheme.space(10))
    .frame(maxWidth: .infinity, alignment: .leading)
    .background(ThemeField())
    .accessibilityElement(children: .contain)
    .accessibilityLabel("Search results for \(title)")
  }
}

private struct PathPiece: Identifiable {
  let id: Int
  let index: Int
  let name: String
  let isEllipsis: Bool
}

private struct NameWidthKey: PreferenceKey {
  static let defaultValue: CGFloat = 0
  static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) { value = nextValue() }
}

/// The path group's search icon (owner, 2026-09-28; it replaced the gallery
/// search bar). Always there: it does what ⌘F does. With Local search
/// installed it opens that panel: at once when loaded, else the pack starts
/// (issue #292) and the panel opens once it attaches; without it, file
/// search, which needs no add-on and no index (docs/design/16 "File search").
private struct PathSearchButton: View {
  @ObservedObject private var search = LocalSearchStore.shared

  var body: some View {
    PathIcon(symbol: "magnifyingglass", enabled: true) {
      // The pack (or a later window's reader) starts on this click, as on ⌘F;
      // with nothing on its way, file search.
      if !search.openSearchWhenReady() { mv_chrome_file_search() }
    }
    .help(search.loaded || search.onDemand ? "Search photos and videos (⌘F)"
          : search.searchAvailable ? "Search photos and videos (⌘F). Local search is starting…"
          : "Find files by name in this folder (⌘F)")
    .accessibilityLabel(search.searchAvailable ? "Search" : "Find files by name")
  }
}

/// A square icon button for the path group, with the bar's hover wash.
private struct PathIcon: View {
  let symbol: String
  let enabled: Bool
  let action: () -> Void
  @State private var hover = false
  var body: some View {
    Button(action: action) {
      Image(systemName: symbol)
        .font(.system(size: 12, weight: .semibold))
        .frame(width: 26, height: 26)
        .background(RoundedRectangle(cornerRadius: MVTheme.radius(4))
          .fill(Color.primary.opacity(hover && enabled ? 0.06 : 0)))
        .contentShape(Rectangle())
    }
    .buttonStyle(.plain)
    .foregroundStyle(enabled ? MVTheme.title : MVTheme.disabled)
    .disabled(!enabled)
    .onHover { hover = $0 }
  }
}
