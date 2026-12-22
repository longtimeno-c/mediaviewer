# Plan — MediaViewer on Apple TV: the home library on the living-room screen

A tvOS app that opens the same library as the iPhone app (`docs/plans/mobile.md`) and shows it on
a TV: browse folders and the whole library, a photo full screen, clips with the system player, and
a slideshow. Written 2026-12-14. It is a forward plan with a built first slice; when a slice lands,
move what it built into a `docs/design/` doc and strike it here.

It edits nothing and sends nothing: no editing, no uploads, no backup, no VPN.

## 1. What is built

| Piece | Where |
|---|---|
| The phone core built for tvOS (device and Simulator) | the `ios-core` CMake path: `CMAKE_SYSTEM_NAME=tvOS` sets `IOS` and `MV_TVOS` (root `CMakeLists.txt`); triplets `tools/vcpkg/triplets/arm64-tvos{,-simulator}.cmake`; `tools/ios/build-core.sh` picks the system from `PLATFORM_NAME` |
| Its run-time smoke and licence check | `tools/ios/run-simulator-smoke.sh <binary> tvOS`; `cmake/ios.cmake` (no ONNX Runtime in the tvOS licence list) |
| CI | `ios-core` runs four legs: iPhone and Apple TV, device and Simulator, the smoke on both Simulators |
| Shared logic, tested | `src.ios/TV/TVPackage` `TVKit`: the stage rule, the connection's notices and wording, slideshow order and timer, settings, the pairing-link reader. `TVKitTests` (33 tests) also covers `MobileKit/LibraryStorage.swift` |
| The screens | `TVUI`: welcome, pairing, first copy, Library / Folders / Settings tabs, viewer, clip player, slideshow |
| The app target | `src.ios/TV/MediaViewerTV.xcodeproj` (scheme `MediaViewerTV`), its own folder; it reuses `MobileKit`, `MobileCore`, `MobileLink` and the phone's `App/MediaViewer/LiveServices.swift` unchanged |

**Reused, not forked.** The TV composes the phone's real services (`LiveServices.services()`): the
same connection, catalogue copy, image ladder, clip routes and SAMPLE. In the shared packages tvOS
differs in three places: `#if os(iOS)` guards around `BGContinuedProcessingTask`, which tvOS does
not have; where the library is kept (below); and sound search's model (152 MB) is never downloaded,
since the TV has no search. `MobileUI` is not used: its idiom is touch.

**Storage.** A tvOS app is given no lasting files of its own beyond a small `UserDefaults`; what it
keeps must be something the system may delete, and Application Support is reported not writable on
a real Apple TV (the Simulator does not enforce it). So on tvOS the library, its albums and its
catalogue live in `Caches` (`LibraryStorage`). The system may clear that while the app is not
running. Launch checks that every file of the installed generation is still there; if not, it
removes the rest and goes back to the first copy. The pairing itself is in the Keychain. Albums
kept only on the TV's copy would go with a clear, but the TV makes none.

**SAMPLE opens with no server.** "Try the sample library" on the welcome screen runs the same
`SAMPLE` pairing as the phone, copies it (130 MB) and opens it. Every TV feature can be demoed
from it, folders and clips included.

### Browse and view

- The library grid and the folder grid are `LazyVGrid`s of `.card` buttons that the focus engine
  moves between. Tiles start from the catalogue's 64 px tile and are replaced by the phone's grid
  thumbnail. SAMPLE has no server to make thumbnails, so there, and only there, a photo's tile is
  made from its original. A clip's original is never fetched for a still.
- Select opens a picture full screen at the screen's native size; left and right step through the
  list; the neighbours' 512 px thumbnails are prefetched, and the original follows when one is
  opened. On a clip, Select or Play/Pause plays it in `AVPlayerViewController`, the
  system player with the standard transport bar and hardware decode. Clips that need converting
  follow the phone's `ClipRoute`s.

### Pictures the desktop blurs (#833)

The TV blurs what the phone blurs, the desktop's `sensitive` set, through the same
`SensitiveImages` in `LiveServices`. Full screen, a blurred picture has a card saying it may be
sensitive; Select shows it until the app leaves the screen. A blurred clip plays only once shown.
A slideshow leaves blurred pictures out: nothing covered is put on a big screen unasked. The phone's
"Require Face ID to show" has no TV equivalent, as an Apple TV has nothing to check with.

### Slideshow

- From a folder, the whole library (the Slideshow button on any grid), or from the picture on
  screen (Play/Pause in the viewer). Photos only; clips are skipped.
- Settings: 3, 5, 8, 15 or 30 seconds per picture; shuffle on or off. Shuffle is a seeded
  Fisher–Yates that starts with the chosen picture.
- A 1.2 s cross-fade: the next picture is decoded at screen size while the current one shows, and
  fades in over it. On a slow link the timer holds the current picture until the next has come, for
  at most 20 s. Play/Pause pauses; left and right skip; Menu leaves.
- The screen stays awake (`isIdleTimerDisabled`) from start to stop, paused included, and is
  released when the slideshow closes.

### Pairing (v1)

A TV keyboard is no way to type a 60-character link, so the pair screen asks for the desktop's
pairing link with the **Continuity Keyboard**: an iPhone near the Apple TV offers to type into the
TV's text field, and the link is pasted there. `PairingInput` takes the first `mediaviewer://pair`
or `mediaviewer://sample` link out of whatever arrives. Then the fingerprint check is the phone's.
"SAMPLE" typed by hand also works.

### Lock

A library whose owner requires a locked app ("Phones must lock MediaViewer", `mobile.md` §12) opens
on the TV with the library's own PIN, which the owner sets on the host with that switch (owner,
2026-12-22: "can we have included with the on switch for face id on the mediaviewer host enter a 6
digit pin? this way phones that deny face id access will still be able to enter pin"). An Apple TV
has no Face ID or passcode (`TVKit/TVLock`, `TVUI/LockScreens`, `MobileKit/LockPin`):

- **On the host.** Turning the switch on asks for 6 digits, twice; "Change PIN…" changes them, and a
  lock turned on before PINs offers "Choose PIN…". The desktop stretches the PIN with Argon2id
  (128 MiB, 3 passes, a fresh salt; `wire/lock_pin.h`) and sends the service only that verifier
  (`set_phone_lock` `pin`). The service keeps it in `serve.json` (`phone_lock_pin`, only with
  `phone_lock`) and sends it in every paired device's caps beside `lock` (`lock_pin`). Off removes
  it. Changing it on a lock already on needs the server passphrase's unlock, as turning the lock
  off does: it adds a way in. A code made while a PIN is set says so (`lock_pin: true`, never the
  PIN). No wire op or ABI number was needed: both are JSON members an older peer ignores.
- **On the TV.** The pairing screen says the PIN will be asked for. A code with the lock and no PIN
  is refused, as before PINs ("ask the owner to choose one"). The verifier comes with the first
  connect and is kept with the pairing, so it holds offline. The PIN is asked at launch and each
  time the app comes back to the screen, on a number pad the remote moves through. A moment away
  (the app switcher) only covers the app. The cover is a window above the app, over a clip or a
  slideshow too. A paired library that needs its PIN and has none yet stays covered with a line
  that says so, "Check again" and Forget. A PIN changed on the host takes effect at the next
  connect.
- **Wrong PINs.** Four tries are free, then each try waits 1, 5 and 15 minutes, then an hour. The
  count is kept in the Keychain, this device only, so a relaunch does not reset it; Forget and a
  new pairing clear it. Nothing else is kept: the device checks what is typed against the
  verifier (`mv_lock_pin_check`). Six digits are a million guesses: the cost makes each one slow.
  The verifier is no stronger than that if it is copied off a device or the server.
- **Demo.** The code `LOCKED` (or `mediaviewer://sample-locked`) is the sample library with its
  owner's lock and the PIN 123456, which the lock screen says. On the phone it shows the phone's own
  required lock: Face ID, or the PIN without it.

### When the connection changes

A newer catalogue lists again behind what is on screen; it never closes a slideshow or a clip.
Access that ended, a removed device, an old service or a server out of reach is said in a line
above the library, with "Try again" where that helps. When a guest's access ends, the core deletes
the copy and whatever was showing from it closes. The code `GUEST`, pasted or typed at pairing,
shows this with no server: the sample library for 10 minutes. A library with no catalogue yet (folders
only) has no Library tab.

## 2. Left out, and why

- **Search.** The phone's meaning search runs the text model in ONNX Runtime. ONNX Runtime ships
  no tvOS build (its iOS package's xcframework has iPhone, Simulator and Mac Catalyst slices), so the TV core links
  `src/infer/ort_none.cpp` and every model load fails cleanly. Memory is not the obstacle: an
  Apple TV 4K (A15, 3 or 4 GB) could hold the text tower. It would take ORT built from source for
  tvOS, or a Core ML export of the text tower. Settings says search is on the iPhone. The
  catalogue's metadata search (dates, places, file names) does not need the model and is the
  cheaper first step (§3).
- **Slideshow of a search result** follows from search.
- **The VPN** is out of scope, and BoringSSL does not build for tvOS in vcpkg (`"platform":
  "!tvos"` in `tools/ios/vcpkg.json`). Driftwire falls back to `tls_none.cpp` as it does on any
  build without BoringSSL. The TV reaches the server by the same direct route as the phone.
- **Backup, editing and uploads** are out by design.

## 3. Next

1. **Pair from the phone.** The TV shows a QR code holding a one-time 256-bit secret and its
   address on the LAN. The phone scans it, opens a TLS-PSK channel (Network.framework) and sends
   the desktop's pairing code. No typing on either device. This needs a screen in `MobileUI` and a
   route in `AppModel`, so it waits until the timeline work there has landed.
2. **Metadata search** on the TV (date, place, name), from the catalogue already on the TV.
3. **Top Shelf**: recent pictures from the library in the Top Shelf extension.
4. Meaning search, if ORT is built for tvOS or the text tower is exported to Core ML (§2).
5. UI tests in `UITests` driving the focus engine, as the iPhone has.

## 4. Owner steps (the Apple developer account)

None of these were attempted.

1. **Bundle id.** `src.ios/Config/MediaViewerTV.xcconfig` uses the iPhone app's id
   (`io.github.longtimeno-c.mediaviewer.mobile`), so the TV app is the same App Store product
   (Universal Purchase). To use that, enable the tvOS platform on the App ID in
   Certificates, Identifiers & Profiles. To ship it as a separate app instead, register
   `io.github.longtimeno-c.mediaviewer.tv` and change the xcconfig line.
2. **App Store Connect.** Add the tvOS platform to the existing app record (or create the new
   record for a separate id).
3. **Signing.** A tvOS development and distribution profile; set `DEVELOPMENT_TEAM` in
   `src.ios/Config/Signing.local.xcconfig`, which the TV xcconfig includes as the phone's does.
4. **Brand assets.** tvOS needs a layered app icon (400×240 and 1280×768 image stacks) and a Top
   Shelf image (1920×720 / 2320×720). The project has no `Assets.xcassets` yet, so an archive will
   fail validation until they are added.
5. **TestFlight.** Archive `MediaViewerTV` for "Any tvOS Device" and upload. App Review notes: the
   welcome screen's "Try the sample library" opens a demo library with no account or server.

## 5. Build and run

```bash
PLATFORM_NAME=appletvsimulator tools/ios/build-core.sh   # the Xcode build phase runs this too
xcodebuild -project src.ios/TV/MediaViewerTV.xcodeproj -scheme MediaViewerTV \
  -destination 'platform=tvOS Simulator,name=Apple TV 4K (3rd generation)' build
(cd src.ios/TV/TVPackage && xcodebuild test -scheme TVPackage-Package \
  -destination 'platform=tvOS Simulator,name=Apple TV 4K (3rd generation)')
tools/ios/run-simulator-smoke.sh build-ios-appletvsimulator/bin/mv_ios_core_smoke tvOS
```

Xcode needs the tvOS Simulator runtime (`xcodebuild -downloadPlatform tvOS`, about 4 GB). In a
debug build, `MV_TV_PAIR_CODE=SAMPLE` in the scheme's environment opens pairing at launch.
