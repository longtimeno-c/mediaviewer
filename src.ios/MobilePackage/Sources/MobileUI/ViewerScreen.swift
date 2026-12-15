// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// §11.1 Viewer: one photo, pinch and swipe. It opens as one object: the tile grows into it and
// sharpens in place. Details share the file: Details is a column on an iPad and a sheet on an iPhone.
import MapKit
import MobileKit
import SwiftUI

struct ViewerScreen: View {
  let request: ViewerRequest
  let namespace: Namespace.ID

  @Environment(AppModel.self) private var model
  @Environment(\.accessibilityReduceMotion) private var reduceMotion
  @Environment(\.horizontalSizeClass) private var sizeClass

  @State private var index: Int
  @State private var chromeShown = true
  @State private var zoomed = false
  @State private var pulling = false
  @State private var jump: PagerJump?
  @AppStorage(Preferences.filmstrip) private var showsFilmstrip = true
  @State private var pageStates: [MediaID: PageState] = [:]
  @State private var showDetails: Bool
  /// Dates taken read from the files themselves, by item.
  @State private var takenDates: [MediaID: Date] = [:]
  /// The clip open on its page (ClipLive, ClipScreen.swift): one at a time, swiped past like a photo.
  @State private var live = ClipLive()
  /// Where the controls end at the top and the filmstrip starts at the bottom, and the screen's
  /// safe area: the room an open clip's page leaves them.
  @State private var headerBottom: CGFloat = 0
  @State private var stripTop: CGFloat?
  /// The top of the card above the filmstrip (a download's progress), when one shows.
  @State private var slotTop: CGFloat?
  @State private var screen = ScreenEdges()
  /// Save to Photos and Share: the original, one at a time (OriginalActions.swift).
  @State private var transfer = OriginalTransfer()
  /// The photos this phone may delete on the server, as asked of each one shown.
  @State private var deletable: [MediaID: Bool] = [:]
  @State private var confirmingDelete = false
  @State private var deleting = false
  @State private var deleteFailure: String?
  /// Add to Album (docs/plans/albums.md §7): the item on screen, while its sheet shows.
  @State private var addingTo: [MediaItem]?
  @State private var hasCollections = false
  /// #833: bumped when something is shown or blurred again, so the Show bar reads again.
  @State private var sensitiveTurn = 0
  @AppStorage(Preferences.sensitiveCheck) private var showNeedsCheck = false

  private struct ScreenEdges: Equatable {
    var bottom: CGFloat = 0
    var safe = EdgeInsets()
  }

  init(request: ViewerRequest, namespace: Namespace.ID) {
    self.request = request
    self.namespace = namespace
    _index = State(initialValue: request.startIndex)
    _showDetails = State(initialValue: request.showDetails)
  }

  private var current: GridEntry { request.entries[index] }

  private var details: some View {
    DetailsScreen(item: current.item, clip: live.index == index ? live.clip : nil)
  }

  private var showsDelete: Bool { model.library.itemsDeletable || deletable[current.item.id] == true }

  var body: some View {
    ZStack {
      Color.black.ignoresSafeArea()
      PagerView(entries: request.entries, startIndex: request.startIndex, images: model.services.images,
                onIndex: pageChanged, onTap: toggleChrome, onZoomed: { zoomed = $0 },
                onPlay: { openClip(at: $0) }, onState: { pageStates[$0] = $1 },
                onPullChanged: { pulling = $0 }, onClose: close,
                onSettled: { model.viewerFocus = "\(request.context)/\($0)" }, jump: jump,
                live: live, liveIndex: live.index, transfer: transfer, model: model)
        .ignoresSafeArea()
      if chromeShown && !pulling {
        chrome.transition(.opacity)
      }
      if currentBlurred && !pulling {
        SensitiveBar { showCurrent() }
          .transition(.opacity)
      }
    }
    .onReceive(NotificationCenter.default.publisher(for: SensitiveImages.changed)) { _ in sensitiveTurn += 1 }
    .onGeometryChange(for: ScreenEdges.self) { proxy in
      ScreenEdges(bottom: proxy.frame(in: .global).maxY + proxy.safeAreaInsets.bottom, safe: proxy.safeAreaInsets)
    } action: { screen = $0 }
    .onChange(of: clipInsets, initial: true) { _, insets in live.insets = insets }
    // A pull to close leaves the page as it is: only a tap shows or hides the controls for it.
    .onChange(of: chromeShown, initial: true) { _, shown in live.chromeShown = shown }
    .task {
      // Opened from a clip's tile: it plays at once, on its page.
      if request.playClip, current.item.kind == .clip, live.index == nil { openClip(at: index) }
    }
    .onDisappear { live.close() }
    .animation(reduceMotion ? nil : .easeOut(duration: 0.15), value: chromeShown && !pulling)
    .statusBarHidden(!chromeShown)
    .persistentSystemOverlays(chromeShown ? .automatic : .hidden)
    // A column on an iPad; a sheet on an iPhone. The inspector's own sheet there, swiped away,
    // could leave showDetails true, so Details never opened again until the viewer was closed
    // (owner, 2026-12-01: "the i button isn't working").
    .inspector(isPresented: sizeClass == .compact ? .constant(false) : $showDetails) {
      details.inspectorColumnWidth(min: 300, ideal: 340, max: 420)
    }
    .sheet(isPresented: sizeClass == .compact ? $showDetails : .constant(false)) {
      details.presentationDetents([.medium, .large])
    }
    .navigationTransition(.zoom(sourceID: "\(request.context)/\(index)", in: namespace))
    .interactiveDismissDisabled(zoomed)
    .sharesOriginals(transfer)
    .sheet(isPresented: Binding(get: { addingTo != nil }, set: { if !$0 { addingTo = nil } })) {
      AddToCollectionSheet(items: addingTo ?? []).environment(model).preferredColorScheme(.dark)
    }
    .task { hasCollections = await model.services.collections.isAvailable() }
    .presentationBackground(.black)
  }

  private func pageChanged(_ new: Int) {
    index = new
    guard live.index != new else { return }
    // Watching one clip and swiping to the next plays it, as Photos does; from a photo, a clip
    // waits for its Play button (each one streams from the server).
    let watching = live.clip.map { $0.isPlaying || $0.phase == .reading } ?? false
    live.close()
    if watching, request.entries[new].item.kind == .clip { openClip(at: new) }
  }

  /// #833: the item on screen is blurred (the desktop's set) and not shown yet.
  private var currentBlurred: Bool {
    _ = sensitiveTurn
    return model.services.sensitive?.isBlurred(current.item) ?? false
  }

  /// Show: Face ID first when Settings asks for it, then the picture (or the clip's Play) until
  /// the app leaves the screen.
  private func showCurrent() {
    let item = current.item
    Task {
      if showNeedsCheck, DeviceOwnerCheck().kind() != nil {
        guard await DeviceOwnerCheck().check(reason: SensitiveCopy.checkReason) else { return }
      }
      model.services.sensitive?.reveal(item)
    }
  }

  private func openClip(at position: Int) {
    guard request.entries.indices.contains(position), request.entries[position].item.kind == .clip else { return }
    // A blurred clip plays only once shown.
    if model.services.sensitive?.isBlurred(request.entries[position].item) == true { return }
    live.open(request.entries[position], at: position, clips: model.services.clips)
  }

  /// The room an open clip's page leaves the controls: below the top bar and above the filmstrip
  /// while they show, the screen's safe area while they are hidden.
  private var clipInsets: EdgeInsets {
    let shown = chromeShown
    let top = shown && headerBottom > 0 ? headerBottom + 8 : screen.safe.top
    let edge = [stripTop, slotTop].compactMap { $0 }.min()
    let bottom: CGFloat
    if shown, let edge, screen.bottom > edge { bottom = screen.bottom - edge + 8 }
    else { bottom = screen.safe.bottom }
    return EdgeInsets(top: top, leading: screen.safe.leading, bottom: bottom, trailing: screen.safe.trailing)
  }

  private func toggleChrome() { chromeShown.toggle() }

  private func close() {
    model.viewerFocus = "\(request.context)/\(index)"
    model.closeViewer(reduceMotion: reduceMotion)
  }

  /// Delete asks first; a photo this phone may not delete (its folder, its role) says so instead.
  private func askDelete() {
    let item = current.item
    Task {
      let can: Bool
      if let known = deletable[item.id] {
        can = known
      } else {
        can = await model.library.changes.canDelete(item)
        deletable[item.id] = can
      }
      if can {
        confirmingDelete = true
      } else {
        deleteFailure = ChangeCopy.line(for: .notAllowed, name: item.fileName)
      }
    }
  }

  /// The photo on screen to the server's trash; the viewer closes onto the grid without it.
  private func deleteCurrent() {
    let item = current.item
    deleting = true
    Task {
      let why = await model.deleteFromViewer(item)
      deleting = false
      if let why {
        deleteFailure = why
      } else {
        model.closeViewer(reduceMotion: reduceMotion)
      }
    }
  }

  private var chrome: some View {
    VStack(spacing: 0) {
      controls
      if showsFilmstrip {
        Filmstrip(entries: request.entries, current: index, images: model.services.images) { target in
          jump = PagerJump(index: target)
        } scrub: { target in
          jump = PagerJump(index: target, animated: false)
        }
        .onGeometryChange(for: CGFloat.self) { $0.frame(in: .global).minY } action: { stripTop = $0 }
        .onDisappear { stripTop = nil }
      }
    }
  }

  private var controls: some View {
    VStack(spacing: 0) {
      ZStack(alignment: .top) {
        HStack(alignment: .top, spacing: 8) {
          Button(action: close) { Image(systemName: "xmark") }
            .buttonStyle(ChromeIconStyle())
            .accessibilityLabel("Close")
            .accessibilityIdentifier(zoomed ? "viewer-close-zoomed" : "viewer-close")
          ShareOriginalButton(item: current.item, transfer: transfer)
          if hasCollections {
            Button { addingTo = [current.item] } label: { Image(systemName: "rectangle.stack.badge.plus") }
              .buttonStyle(ChromeIconStyle())
              .accessibilityLabel("Add to Album")
              .accessibilityIdentifier("viewer-add-to-album")
          }
          Spacer(minLength: 0)
          // There for every photo once this library has let one be deleted, so it does not come
          // and go (pushing Save under a finger) as photos are swiped; one this phone may not
          // delete says so when tapped.
          if showsDelete {
            Button { askDelete() } label: { Image(systemName: "trash") }
              .buttonStyle(ChromeIconStyle())
              .disabled(deleting)
              .accessibilityLabel("Delete")
              .accessibilityIdentifier("viewer-delete")
          }
          SaveOriginalButton(item: current.item, transfer: transfer)
          Button { showDetails = true } label: { Image(systemName: "info") }
            .buttonStyle(ChromeIconStyle())
            .accessibilityLabel("Details")
        }
        // Delete from wherever the photo was opened (All media, a search, a person), not only from
        // a folder's Select (owner, 2026-12-01): it goes to the trash on the server.
        .confirmationDialog(ChangeCopy.deleteTitle(1, name: current.item.fileName), isPresented: $confirmingDelete,
                            titleVisibility: .visible) {
          Button("Delete", role: .destructive) { deleteCurrent() }
          Button("Cancel", role: .cancel) {}
        } message: {
          Text(ChangeCopy.deleteMessage(1, sample: model.connection.isSample))
        }
        .alert(deleteFailure ?? "", isPresented: Binding(get: { deleteFailure != nil }, set: { if !$0 { deleteFailure = nil } })) {
          Button("OK", role: .cancel) {}
        }
        // Centred on the screen whatever sits at either end, kept clear of the buttons.
        Text((takenDates[current.item.id] ?? current.item.capturedAt).formatted(date: .abbreviated, time: .shortened))
          .font(.footnote.monospacedDigit())
          .foregroundStyle(.white)
          .multilineTextAlignment(.center)
          .padding(.horizontal, 12)
          .padding(.vertical, 6)
          .background(Capsule().fill(.black.opacity(0.5)))
          .dynamicTypeSize(...DynamicTypeSize.xxLarge)
          .padding(.top, 7)
          // Clear of the buttons at each end: a third on the right when Delete is there.
          .padding(.leading, hasCollections ? 148 : 96)
          .padding(.trailing, showsDelete ? 148 : 96)
      }
      .onGeometryChange(for: CGFloat.self) { $0.frame(in: .global).maxY } action: { headerBottom = $0 }
      // The photo's own date taken, from its file: right when the catalogue dated it by the
      // file's time (a folder copied in today).
      .task(id: current.item.id) {
        let item = current.item
        if let date = await model.services.images.photoFacts(for: item)?.capturedAt { takenDates[item.id] = date }
      }
      .task(id: current.item.id) {
        let item = current.item
        guard deletable[item.id] == nil else { return }
        let can = await model.library.changes.canDelete(item)
        deletable[item.id] = can
        if can { model.library.itemsDeletable = true }
      }
      Spacer(minLength: 0)
      bottomSlot
        .frame(maxWidth: Theme.readableWidth)
        .onGeometryChange(for: CGRect.self) { $0.frame(in: .global) } action: { frame in
          slotTop = frame.height > 0 ? frame.minY : nil
        }
    }
    .padding(12)
  }

  @ViewBuilder
  private var bottomSlot: some View {
    if transfer.state(for: current.item) != nil {
      slotCard { OriginalProgress(item: current.item, transfer: transfer) }
    } else {
      switch pageStates[current.item.id] {
      case .refining(let done, let total):
        slotCard {
          ProgressLine(verb: "Loading original",
                       fraction: fraction(done, total),
                       detail: done.flatMap { d in total.map { ProgressWords.amounts(d, of: $0) } },
                       key: "original-\(current.id)")
        }
      case .failed(let failure):
        slotCard {
          Text(FailureCopy.line(for: failure, sample: model.connection.isSample))
            .font(.footnote)
            .foregroundStyle(Theme.title)
            .frame(maxWidth: .infinity, alignment: .leading)
            .accessibilityAddTraits(.isStaticText)
        }
      default:
        EmptyView()
      }
    }
  }

  private func fraction(_ done: Int64?, _ total: Int64?) -> Double? {
    guard let done, let total, total > 0 else { return nil }
    return Double(done) / Double(total)
  }

  private func slotCard<Content: View>(@ViewBuilder _ content: () -> Content) -> some View {
    content()
      .padding(Theme.inset)
      .background(RoundedRectangle(cornerRadius: Theme.cardRadius).fill(Theme.surface))
      .arrives(reduceMotion: reduceMotion)
  }

}

// MARK: Filmstrip

/// The Mac's bottom strip, for a phone, scrubbed as Photos' is: dragging it shows the photo whose
/// cell is in the middle, one cut per cell, and it comes to rest on a cell. A tap goes to that
/// photo. It follows the page once a swipe has settled, and shows and hides with the rest of the
/// viewer's controls.
private struct Filmstrip: View {
  let entries: GridSource
  let current: Int
  let images: ImageLadder
  let choose: (Int) -> Void
  /// The cell in the middle while the person moves the strip: the pager cuts to it.
  let scrub: (Int) -> Void

  @Environment(\.accessibilityReduceMotion) private var reduceMotion
  /// The cell in the middle of the strip.
  @State private var centred: Int?
  /// The person is moving the strip (a drag, or the coast after one): what comes to the middle
  /// leads the pager, rather than the pager leading the strip.
  @State private var scrubbing = false
  private static let cellSide: CGFloat = 48
  private static let spacing: CGFloat = 4

  var body: some View {
    GeometryReader { space in
      ScrollView(.horizontal, showsIndicators: false) {
        // Lazy, so a very large library builds only the cells on screen.
        LazyHStack(spacing: Self.spacing) {
          ForEach(entries.indices, id: \.self) { index in
            Button { choose(index) } label: {
              FilmstripCell(entry: entries[index], images: images, side: Self.cellSide, isCurrent: index == current)
            }
            .buttonStyle(TileButtonStyle())
            .accessibilityLabel(entries[index].accessibilityName)
            .accessibilityAddTraits(index == current ? .isSelected : [])
            .id(index)
          }
        }
        .scrollTargetLayout()
        .padding(.vertical, 8)
      }
      // Margins of half the strip less half a cell: the first and the last photo reach the middle
      // too, and a cell at rest sits there.
      .contentMargins(.horizontal, max(0, (space.size.width - Self.cellSide) / 2), for: .scrollContent)
      .scrollTargetBehavior(.viewAligned)
      .scrollPosition(id: $centred, anchor: .center)
      .onScrollPhaseChange { _, phase in
        scrubbing = phase == .interacting || phase == .decelerating
        // At rest on a cell the scrub has already shown: nothing more to do.
        if !scrubbing, let centred, centred != current { scrub(centred) }
      }
      .onChange(of: centred) { _, new in
        guard scrubbing, let new, new != current, entries.indices.contains(new) else { return }
        scrub(new)
      }
      .onAppear { centred = current }
      .onChange(of: current) { _, new in
        // The strip leads while it is being moved; otherwise it follows the page.
        guard !scrubbing, new != centred else { return }
        withAnimation(reduceMotion ? nil : .easeOut(duration: 0.2)) { centred = new }
      }
    }
    .accessibilityIdentifier("scrolls-sideways")  // a test may let its last item sit past the edge
    .frame(height: Self.cellSide + 16)
    .background(Color.black.opacity(0.55).ignoresSafeArea(edges: .bottom))
  }
}

private struct FilmstripCell: View {
  let entry: GridEntry
  let images: ImageLadder
  let side: CGFloat
  let isCurrent: Bool
  @State private var loaded: UIImage?
  @State private var missing = false

  var body: some View {
    Theme.surface
      .overlay {
        if let image = loaded ?? images.cachedImage(for: entry.item.id) {
          Image(uiImage: image).resizable().interpolation(.medium).scaledToFill()
        } else if missing {
          Image(systemName: entry.item.kind == .clip ? "film" : "photo")
            .font(.system(size: 14))
            .foregroundStyle(Theme.body.opacity(0.6))
        }
      }
      .frame(width: side, height: side)
      .clipped()
      .overlay(alignment: .bottomTrailing) {
        if entry.item.kind == .clip {
          Image(systemName: "play.fill")
            .font(.system(size: 9))
            .foregroundStyle(.white)
            .padding(3)
            .shadow(radius: 1)
        }
      }
      // Selection lifts: the one on screen is bright, the others recede.
      .opacity(isCurrent ? 1 : 0.55)
      .scaleEffect(isCurrent ? 1.08 : 1)
      .animation(.easeOut(duration: 0.15), value: isCurrent)
      .task(id: entry.item.id) {
        missing = false
        loaded = nil
        if images.cachedImage(for: entry.item.id) == nil {
          loaded = await images.placeholder(for: entry.item)
        }
        if let sharper = await images.thumbnail(for: entry.item) { loaded = sharper }
        if loaded == nil, images.cachedImage(for: entry.item.id) == nil, !Task.isCancelled { missing = true }
      }
  }
}

// MARK: Details

/// A card: one fill, its rows inside.
struct InfoCard<Content: View>: View {
  @ViewBuilder var content: Content

  var body: some View {
    VStack(spacing: 12) { content }
      .padding(Theme.inset)
      .frame(maxWidth: .infinity, alignment: .leading)
      .background(RoundedRectangle(cornerRadius: Theme.cardRadius).fill(Theme.surface))
  }
}

/// A label and its value on one line, or stacked once type is too large to fit both.
struct InfoRow: View {
  let label: String
  let value: String

  var body: some View {
    ViewThatFits(in: .horizontal) {
      HStack(alignment: .firstTextBaseline, spacing: 8) {
        Text(label).font(.subheadline).foregroundStyle(Theme.body).fixedSize()
        Spacer(minLength: 8)
        Text(value).font(.subheadline.monospacedDigit()).foregroundStyle(Theme.title).fixedSize()
      }
      VStack(alignment: .leading, spacing: 2) {
        Text(label).font(.subheadline).foregroundStyle(Theme.body)
        Text(value).font(.subheadline.monospacedDigit()).foregroundStyle(Theme.title)
          .fixedSize(horizontal: false, vertical: true)
      }
      .frame(maxWidth: .infinity, alignment: .leading)
    }
    .accessibilityElement(children: .combine)
  }
}

struct DetailsScreen: View {
  let item: MediaItem
  /// The clip open on this page, when it is one: its stream's facts.
  var clip: ClipModel? = nil
  @Environment(AppModel.self) private var model
  @State private var details: MediaDetails?
  @State private var facts: PhotoFacts?
  @State private var video: VideoFacts?

  var body: some View {
    ScrollView {
      VStack(spacing: 12) {
        InfoCard {
          // The file's own date taken wins: the catalogue's falls back to the file's time.
          InfoRow(label: "Date", value: (facts?.capturedAt ?? video?.takenAt ?? item.capturedAt).formatted(date: .long, time: .shortened))
          if let place = details?.place { InfoRow(label: "Place", value: place) }
          if let duration = item.duration { InfoRow(label: "Length", value: .clockFrom(duration)) }
        }
        // A clip's place from its own tags too, as a photo's from its head.
        if let location = facts?.location ?? video?.location { LocationCard(point: location, place: details?.place) }
        if item.kind == .clip { videoCard }
        let camera = facts?.camera ?? details?.camera ?? video?.camera
        let lens = facts?.lens ?? details?.lens
        let exposure = facts?.exposure ?? details?.exposure
        if camera != nil || lens != nil || exposure != nil {
          InfoCard {
            if let camera { InfoRow(label: "Camera", value: camera) }
            if let lens { InfoRow(label: "Lens", value: lens) }
            if let exposure { InfoRow(label: "Exposure", value: exposure) }
          }
        }
        InfoCard {
          InfoRow(label: "File", value: item.fileName)
          if let details {
            InfoRow(label: "Folder", value: details.folderPath)
            InfoRow(label: "Format", value: details.formatName)
            InfoRow(label: "Size", value: ProgressWords.size(details.fileBytes))
          }
          if let facts, facts.width > 0, facts.height > 0 {
            InfoRow(label: "Dimensions", value: "\(facts.width) × \(facts.height)")
          } else if item.pixelWidth > 0 {
            InfoRow(label: "Dimensions", value: "\(item.pixelWidth) × \(item.pixelHeight)")
          }
          if let colour = facts?.colourSpace { InfoRow(label: "Colour space", value: colour) }
          if let madeWith = facts?.madeWith { InfoRow(label: "Made with", value: madeWith) }
          if let rating = facts?.rating { InfoRow(label: "Rating", value: Self.rating(rating)) }
          if let comment = facts?.comment { InfoRow(label: "Comment", value: comment) }
        }
      }
      .padding(Theme.inset)
    }
    .background(Theme.ground)
    .task(id: item.id) { details = try? await model.services.library.details(for: item) }
    .task(id: item.id) { facts = await model.services.images.photoFacts(for: item) }
    // The stream's facts come once it plays: asked again when its phase changes.
    .task(id: "\(item.id.raw)|\(clip.map { "\($0.phase)" } ?? "")") { video = await clip?.videoFacts() }
  }

  /// The desktop's rating words: stars, or "Rejected".
  static func rating(_ value: Int) -> String {
    value < 0 ? "Rejected" : String(repeating: "★", count: min(value, 5)) + String(repeating: "☆", count: max(0, 5 - value))
  }

  @ViewBuilder
  private var videoCard: some View {
    InfoCard {
      if let video {
        if let resolution = video.resolution { InfoRow(label: "Resolution", value: resolution) }
        if let frameRate = video.frameRate { InfoRow(label: "Frame rate", value: frameRate) }
        if video.converted {
          InfoRow(label: "Playing as", value: "Converted by your server for this phone")
        } else {
          if let codec = video.codec { InfoRow(label: "Codec", value: codec) }
          if let range = video.dynamicRange { InfoRow(label: "Range", value: range) }
          if let bitRate = video.bitRate { InfoRow(label: "Bit rate", value: bitRate) }
          if let audio = video.audio { InfoRow(label: "Audio", value: audio) }
        }
      } else {
        Text(clip == nil ? "Play the clip to see its resolution, frame rate and codec." : "Reading the clip…")
          .font(.subheadline)
          .foregroundStyle(Theme.body)
          .frame(maxWidth: .infinity, alignment: .leading)
      }
    }
  }
}

/// Where the photo was taken: a map with its pin, which opens Apple Maps there.
struct LocationCard: View {
  let point: GeoPoint
  let place: String?
  @Environment(\.openURL) private var openURL

  private var coordinate: CLLocationCoordinate2D {
    CLLocationCoordinate2D(latitude: point.latitude, longitude: point.longitude)
  }

  var body: some View {
    InfoCard {
      Map(initialPosition: .region(MKCoordinateRegion(center: coordinate, latitudinalMeters: 1200, longitudinalMeters: 1200)),
          interactionModes: []) {
        Marker(place ?? "Taken here", coordinate: coordinate)
      }
      .frame(height: 180)
      .clipShape(RoundedRectangle(cornerRadius: 10))
      .allowsHitTesting(false)
      .contentShape(Rectangle())
      .onTapGesture { openMaps() }
      .accessibilityElement()
      .accessibilityLabel("Map of where this was taken")
      .accessibilityAddTraits(.isButton)
      .accessibilityAction { openMaps() }
      InfoRow(label: "Location", value: Self.coordinates(point))
      if let altitude = point.altitude { InfoRow(label: "Altitude", value: "\(Int(altitude.rounded())) m") }
      Button(action: openMaps) {
        Label("Open in Maps", systemImage: "map")
          .font(.subheadline)
          .frame(maxWidth: .infinity, alignment: .leading)
      }
      .tint(Theme.title)
    }
  }

  private func openMaps() {
    if let url = Self.mapsURL(point, name: place) { openURL(url) }
  }

  /// Apple Maps at the point, pinned, named after the place when the catalogue knows it.
  static func mapsURL(_ point: GeoPoint, name: String?) -> URL? {
    var parts = URLComponents(string: "https://maps.apple.com/")
    let ll = String(format: "%.6f,%.6f", point.latitude, point.longitude)
    parts?.queryItems = [URLQueryItem(name: "ll", value: ll), URLQueryItem(name: "q", value: name ?? "Photo")]
    return parts?.url
  }

  /// "51.50722° N, 0.12750° W".
  static func coordinates(_ point: GeoPoint) -> String {
    String(format: "%.5f° %@, %.5f° %@", abs(point.latitude), point.latitude < 0 ? "S" : "N",
           abs(point.longitude), point.longitude < 0 ? "W" : "E")
  }
}

/// #833: over a blurred picture, what it is and the one way to see it. Says nothing of what the
/// picture is: someone looking over a shoulder learns only that it is covered.
private struct SensitiveBar: View {
  let show: () -> Void

  var body: some View {
    VStack(spacing: 12) {
      Image(systemName: "eye.slash.fill").font(.title2).accessibilityHidden(true)
      Text(SensitiveCopy.covered).font(.callout.weight(.medium)).multilineTextAlignment(.center)
      Button(SensitiveCopy.show, action: show)
        .buttonStyle(.borderedProminent)
        .accessibilityIdentifier("sensitive-show")
    }
    .foregroundStyle(.white)
    .padding(20)
    .background(RoundedRectangle(cornerRadius: 16).fill(.black.opacity(0.55)))
    .accessibilityElement(children: .contain)
  }
}

enum SensitiveCopy {
  static let covered = "This picture may be sensitive."
  static let show = "Show"
  static let checkReason = "Show this picture"
  static let settingsTitle = "Sensitive content"
  static let checkToggle = "Require Face ID to show"
  static let footer = "Pictures your Mac or PC blurs (Settings → Local search → Sensitive content there) are blurred here too. Show lasts until you leave the app."
}
