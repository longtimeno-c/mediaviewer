// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Full screen on the TV (docs/plans/apple-tv.md): a photo fitted to the screen, sharpened as the
// ladder brings better copies; left and right on the remote move through the list; Play/Pause
// starts a slideshow from a photo; Select or Play/Pause on a clip plays it in AVPlayerViewController, which decodes
// in hardware and gives tvOS's own transport controls (scrubbing, skip, info). Menu goes back.
// A picture the desktop blurs (#833) shows blurred, with a card; Select shows it until the app
// leaves the screen. A blurred clip plays only once shown.
import AVKit
import MobileKit
import SwiftUI
import TVKit

#if os(tvOS)  // the TV's own screens; the package also builds for iOS, for TVKit's tests

/// The best picture of one item that has arrived so far, fitted to the screen. A clip's is its
/// thumbnail only: the ladder's last step is the whole original, which for a clip is the film.
struct FittedPicture: View {
  let item: MediaItem
  let images: ImageLadder
  @State private var image: UIImage?
  @State private var failed = false

  var body: some View {
    ZStack {
      if let image {
        Image(uiImage: image).resizable().scaledToFit()
      } else if failed {
        Label("This picture isn't available now.", systemImage: "exclamationmark.triangle")
          .foregroundStyle(.secondary)
      } else {
        ProgressView()
      }
    }
    .frame(maxWidth: .infinity, maxHeight: .infinity)
    .task(id: item.id) { await load() }
  }

  private func load() async {
    image = images.cachedImage(for: item.id)
    failed = false
    if item.kind == .clip {
      let thumb = await images.thumbnail(for: item)
      guard !Task.isCancelled else { return }
      if let thumb { image = thumb } else if image == nil { failed = true }
      return
    }
    let screen = UIScreen.main.nativeBounds.size
    do {
      for try await event in images.ladder(for: item, fittingPixels: screen) {
        guard !Task.isCancelled else { return }
        if case .image(let picture, _) = event { image = picture }
      }
    } catch {
      guard !Task.isCancelled else { return }
      if image == nil { failed = true }
    }
  }
}

struct ViewerScreen: View {
  @Bindable var model: TVModel
  let list: any MediaList
  @State private var index: Int
  @State private var playing: MediaItem?
  @State private var slideshow = false
  /// #833: bumped when something is shown or blurred again, so the card reads again.
  @State private var sensitiveTurn = 0
  @Environment(\.dismiss) private var dismiss

  init(model: TVModel, list: any MediaList, start: Int) {
    self.model = model
    self.list = list
    _index = State(initialValue: start)
  }

  var body: some View {
    let item = list.item(at: index)
    ZStack {
      Color.black.ignoresSafeArea()
      FittedPicture(item: item, images: model.services.images)
        .ignoresSafeArea()
      if blurred(item) {
        SensitiveCard()
      } else if item.kind == .clip {
        VStack(spacing: 16) {
          Image(systemName: "play.circle.fill").font(.system(size: 120))
          Text("Press Select to play").font(.headline)
        }
        .foregroundStyle(.white)
        .shadow(radius: 12)
      }
      VStack {
        Spacer()
        HStack {
          Text(item.fileName)
          Spacer()
          Text(item.capturedAt.formatted(date: .long, time: .shortened))
          Text("\(index + 1) of \(list.count)")
        }
        .font(.callout)
        .foregroundStyle(.white.opacity(0.85))
        .padding(.horizontal, 80).padding(.top, 60).padding(.bottom, 60)
        .background {  // keeps the caption readable over a bright picture
          LinearGradient(colors: [.clear, .black.opacity(0.6)], startPoint: .top, endPoint: .bottom)
        }
      }
      .ignoresSafeArea()
    }
    .focusable()
    .accessibilityIdentifier("tv.viewer")
    .onMoveCommand { direction in
      switch direction {
      case .left: step(-1)
      case .right: step(1)
      default: break
      }
    }
    .onPlayPauseCommand {  // a clip plays (once shown); from a photo, the slideshow
      if item.kind == .clip {
        if !blurred(item) { playing = item }
      } else {
        slideshow = true
      }
    }
    .onTapGesture {  // Select on the remote
      if blurred(item) {
        model.services.sensitive?.reveal(item)
      } else if item.kind == .clip {
        playing = item
      }
    }
    .onReceive(NotificationCenter.default.publisher(for: SensitiveImages.changed)) { _ in sensitiveTurn += 1 }
    .onAppear { prefetch() }
    .onChange(of: index) { prefetch() }
    .fullScreenCover(item: $playing) { clip in
      ClipPlayerScreen(clips: model.services.clips, item: clip)
    }
    .fullScreenCover(isPresented: $slideshow) {
      SlideshowScreen(model: model, list: list, start: index)
    }
  }

  /// #833: in the desktop's set and not shown since the app came to the screen.
  private func blurred(_ item: MediaItem) -> Bool {
    _ = sensitiveTurn
    return model.services.sensitive?.isBlurred(item) ?? false
  }

  private func step(_ by: Int) {
    let next = index + by
    guard next >= 0, next < list.count else { return }
    index = next
  }

  /// The neighbours on either side, so moving through is instant (§8.2's ±2).
  private func prefetch() {
    let around = (max(0, index - 2)...min(list.count - 1, index + 2)).filter { $0 != index }.map { list.item(at: $0) }
    model.services.images.prefetch(around, fittingPixels: UIScreen.main.nativeBounds.size)
  }
}

/// #833: over a blurred picture, only that it is covered and how to see it; nothing of what it is.
private struct SensitiveCard: View {
  var body: some View {
    VStack(spacing: 20) {
      Image(systemName: "eye.slash.fill").font(.system(size: 64)).accessibilityHidden(true)
      Text("This picture may be sensitive.").font(.title3.weight(.medium))
      Text("Press Select to show it.").font(.callout).foregroundStyle(.white.opacity(0.8))
    }
    .foregroundStyle(.white)
    .padding(48)
    .background(RoundedRectangle(cornerRadius: 24).fill(.black.opacity(0.55)))
    .accessibilityElement(children: .combine)
    .accessibilityIdentifier("tv.sensitive")
  }
}

/// A clip, played by AVKit over the same route the phone uses (a stream from the server).
struct ClipPlayerScreen: View {
  let clips: ClipService
  let item: MediaItem
  @State private var player: AVPlayer?
  @State private var problem: String?
  @Environment(\.dismiss) private var dismiss

  var body: some View {
    ZStack {
      Color.black.ignoresSafeArea()
      if let player {
        PlayerController(player: player, title: item.fileName).ignoresSafeArea()
      } else if let problem {
        VStack(spacing: 32) {
          Text(problem).font(.title3).multilineTextAlignment(.center)
          Button("Back") { dismiss() }
        }
        .padding(80)
      } else {
        ProgressView()
      }
    }
    .task { await open() }
    .onDisappear { player?.pause() }
  }

  private func open() async {
    let route = await clips.route(for: item)
    guard !Task.isCancelled else { return }  // left while it was asked: nothing plays behind the list
    switch route {
    case .stream(let asset), .converted(let asset):
      let player = AVPlayer(playerItem: AVPlayerItem(asset: asset))
      self.player = player
      player.play()
    case .tooBigToStream(let needed, let available, _):
      problem = "This clip needs about \(needed) Mbit/s and the connection to your server gives \(available). Play it at home, on the same network as your server."
    case .notPlayableHere(let container, _):
      problem = "Apple TV can't play \(container) files."
    case .unavailable:
      problem = "This clip isn't available now. Check your server is on, then try again."
    }
  }
}

/// AVPlayerViewController: tvOS's own transport bar, info panel and remote handling.
struct PlayerController: UIViewControllerRepresentable {
  let player: AVPlayer
  let title: String

  func makeUIViewController(context: Context) -> AVPlayerViewController {
    let controller = AVPlayerViewController()
    controller.player = player
    let titleItem = AVMutableMetadataItem()
    titleItem.identifier = .commonIdentifierTitle
    titleItem.value = title as NSString
    player.currentItem?.externalMetadata = [titleItem]
    return controller
  }

  func updateUIViewController(_ controller: AVPlayerViewController, context: Context) {
    if controller.player !== player { controller.player = player }
  }
}

/// Opens a slideshow of a list: finds its photos, then runs it.
struct SlideshowScreen: View {
  @Bindable var model: TVModel
  let list: any MediaList
  let start: Int?
  @State private var runner: SlideshowRunner?

  var body: some View {
    ZStack {
      Color.black.ignoresSafeArea()
      if let runner {
        SlideshowPlayer(model: model, list: list, runner: runner)
      } else {
        ProgressView()
      }
    }
    .task {
      guard runner == nil else { return }
      // #833: what the desktop blurs is left out, unless it was shown on this TV just now.
      let sensitive = model.services.sensitive
      let photos = await SlideshowOrder.photoCandidates(of: list, leaveOut: { sensitive?.isBlurred($0) ?? false })
      guard !Task.isCancelled else { return }
      let settings = model.slideshowSettings
      let order = SlideshowOrder(candidates: photos, startingAt: start, shuffle: settings.shuffle,
                                 seed: UInt64.random(in: 0...UInt64.max))
      runner = SlideshowRunner(order: order, settings: settings, waitsForPictures: true,
                               keepAwake: { UIApplication.shared.isIdleTimerDisabled = $0 })
    }
  }
}

/// The slideshow (TVKit's SlideshowRunner): one picture after another with a gentle cross-fade,
/// the screen kept awake while it runs. Play/Pause pauses it, left and right skip, Menu ends it.
struct SlideshowPlayer: View {
  @Bindable var model: TVModel
  let list: any MediaList
  let runner: SlideshowRunner
  /// The pictures decoded at screen size: the one showing and the next, so a fade is to a sharp
  /// picture rather than a tile or a spinner.
  @State private var pictures: [Int: UIImage] = [:]
  @State private var shown: Int?
  @State private var leaving: Int?
  @State private var arrival: Double = 1
  /// Counts the fades, so one cut short by a skip does not end the next one's.
  @State private var fade = 0

  var body: some View {
    ZStack {
      Color.black.ignoresSafeArea()
      if let index = runner.currentIndex {
        // The cross-fade, drawn as two layers: the picture leaving stays whole underneath while
        // the arriving one fades in over it, then the leaving one goes. The screen never dips to
        // black between them.
        if let leaving, leaving != index {
          slide(leaving)
        }
        slide(index).opacity(arrival)
      } else {
        Text("There are no photos here to show.").foregroundStyle(.secondary)
      }
      if runner.isPaused {
        Label("Paused", systemImage: "pause.fill")
          .font(.headline)
          .padding(.horizontal, 24).padding(.vertical, 12)
          .background(.ultraThinMaterial, in: Capsule())
          .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topTrailing)
          .padding(60)
      }
    }
    .focusable()
    .accessibilityIdentifier("tv.slideshow")
    .onPlayPauseCommand { runner.togglePause() }
    .onMoveCommand { direction in
      switch direction {
      case .left: runner.previous()
      case .right: runner.next()
      default: break
      }
    }
    .onChange(of: runner.currentIndex) { old, _ in
      leaving = old
      arrival = 0
      fade += 1
      let mine = fade
      withAnimation(.easeInOut(duration: SlideshowSettings.crossFade)) {
        arrival = 1
      } completion: {
        if fade == mine { leaving = nil }
      }
    }
    .onAppear { runner.start() }
    .task(id: runner.position) { await preload() }
    .onDisappear { runner.stop() }
  }

  /// One picture, full screen: the decoded one when it is ready, else whatever the ladder has.
  private func slide(_ index: Int) -> some View {
    Group {
      if let picture = pictures[index] {
        Image(uiImage: picture).resizable().scaledToFit()
          .frame(maxWidth: .infinity, maxHeight: .infinity)
      } else {
        FittedPicture(item: list.item(at: index), images: model.services.images)
      }
    }
    .id(index)
    .ignoresSafeArea()
  }

  /// Decodes the showing picture and the next one while this one shows, and drops the rest; the
  /// one leaving stays until its fade is over, or it would go blank as it fades.
  private func preload() async {
    let wanted = [runner.currentIndex, runner.nextIndex].compactMap { $0 }
    let leaving = shown
    shown = runner.currentIndex
    pictures = pictures.filter { wanted.contains($0.key) || $0.key == leaving }
    runner.ready = Set(pictures.keys)
    for index in wanted where pictures[index] == nil {
      var best: UIImage?
      do {
        for try await event in model.services.images.ladder(for: list.item(at: index),
                                                            fittingPixels: UIScreen.main.nativeBounds.size) {
          if case .image(let picture, _) = event { best = picture }
        }
      } catch {}  // FittedPicture shows what it can, or says it isn't available
      guard !Task.isCancelled else { return }
      if let best { pictures[index] = best }
      runner.ready.insert(index)  // also when it will not come: the show goes on
    }
  }
}
#endif
