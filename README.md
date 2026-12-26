# MediaViewer

**Open a camera dump the moment you double-click it. Pan a 42-megapixel RAW without dropping a frame.
Find any photo, or any moment in any video, by typing what you remember.**

MediaViewer is a fast, keyboard-first viewer for the folder that comes off your camera: photos, RAW and
video side by side in one window, with music and documents when you want them. It draws on its own GPU surface
(Direct3D 11 on Windows, Metal on the Mac) instead of a stock image or media-player control, so decoding never
stands between you and the screen. It runs natively on Windows and macOS, and an iPhone and iPad app searches
the same library from your pocket, served by your own computer. Nothing about your files ever
goes to anyone else's server.

![MediaViewer on a Mac showing a photo with the filmstrip underneath](docs/img/mac-viewer.jpg)

### At a glance

| | |
|---|---|
| **Instant** | A RAW preview on screen in 47–89 ms on a Windows PC and 28–50 ms on a Mac, the next photo ready in under 0.2 ms, zero dropped frames while panning |
| **Everything in one window** | Photos, camera RAW, HEIC, AVIF, animated GIF/WebP, HDR video, MP3/M4A, PDF and Word |
| **Search what's in them** | "dog on a beach", "happy birthday", "videos of Anna": photos and the exact moments in clips, all computed on your machine |
| **People** | Faces grouped into people. Name someone once, then find every photo and clip they are in |
| **Edit without fear** | Crop, straighten, colour, lossless rotate, edit any metadata tag, trim and cut video. Originals are never touched |
| **On your phone** | The iPhone and iPad app searches your whole library on the phone itself, even with no signal, and streams the photos and clips from home |
| **Your own server** | The Mac or Windows PC you already have (a Synology NAS next): one guided setup shares your folders with your phones and your other computers, encrypted end to end |
| **Import and back up** | Verified copies from a card at network speed, sorted by date, duplicates skipped. Back up your whole Photos library to a NAS |
| **Make it yours** | Every key remappable, with built-in themes and more from anyone, installed from a file or a link |
| **Private by design** | No account, no cloud, no upload. Telemetry is off unless you turn it on |

## Download

| | |
|---|---|
| **Windows 10/11, x64** | `MediaViewer-<version>-Setup.exe` from the [latest release](https://github.com/longtimeno-c/mediaviewer/releases/latest) |
| **Mac, macOS 14+, Apple Silicon and Intel** | `MediaViewer-<version>.dmg` from the [latest release](https://github.com/longtimeno-c/mediaviewer/releases/latest) |

Free and open source. Windows may show a SmartScreen warning the first time: the installer is not Authenticode-signed. Checksums are on each release page.

Setup's Finish page offers to delete the setup `.exe` once it closes. On a Mac, the first-launch setup sheet offers to eject the MediaViewer disk and move the `.dmg` to the Trash. Both boxes start ticked.

### driftwire, on the command line

Send files to MediaViewer or another driftwire nearby, or anywhere with a code, straight from a terminal. No MediaViewer needed.

```sh
curl -fsSL https://longtimeno-c.github.io/mediaviewer/driftwire/install.sh | sh     # Linux (or apt and dnf)
brew install longtimeno-c/tap/driftwire                                              # macOS
irm https://longtimeno-c.github.io/mediaviewer/driftwire/install.ps1 | iex           # Windows (PowerShell)
```

driftwire tells you when a new version is out, and `driftwire update` installs it the way you installed it: your package manager on Linux, `brew upgrade` on a Mac, the same line again on Windows. No Homebrew on your Mac? The Linux line installs it there too. apt and dnf instructions are on [driftwire's page](https://longtimeno-c.github.io/mediaviewer/driftwire/).

---

## Speed you can measure

Every number below comes from the app's own harnesses, and the raw reports are in [`docs/perf/`](docs/perf/).
Measured on a Ryzen 7 5700X3D, RTX 4070 and a 59.95 Hz display (2026-11-18). One desktop, not a lab matrix.

| | |
|---|---|
| **0 dropped frames** | 60 s of animated panning on a 42 MP Sony RAW: 3,597 frames, p99 17.10 ms on a 16.68 ms refresh |
| **47–89 ms** | Time for a camera RAW's preview to appear (three runs of five cameras; one Nikon run took 134 ms); the full-resolution decode then cross-fades in without moving your view. A HEIC: 32 ms |
| **0.03 % CPU, 0 presents** | Cost of a still image sitting on screen. Idle means idle |
| **0.2 ms, then the next refresh** | Arrow to the next photo once it has been decoded ahead. The frame is ready in 0.2 ms; a 60 Hz monitor shows it within 16.7 ms |
| **45–68 ms** | Jump to a RAW that was not next to the current one: its embedded preview, about the same as opening that file |
| **0 dropped presents** | 60 s of 1080p HEVC on screen: 3,597 presents, p99 17.25 ms; the selector skipped 1 video frame. Over 120 s the audio/video error ends at p99 2.2 ms |
| **0.6 s to the window, 0.3 s to the photo** | Launch to a usable window (median of 10 warm launches), and to a 42 MP Sony RAW's first pixel when opened with it |

### Stills

**Panning.** Two 60 s soaks, including a 42 MP Sony RAW. The line at 16.68 ms is one refresh of this display.

![Frame pacing over two 60 second soaks](docs/img/perf-pacing.svg)

**First pixel.** Embedded preview first. The grey bar is the full decode that replaces it.

![Time to first pixel for five camera RAW formats and HEIC](docs/img/perf-first-pixel.svg)

**Next photo.** Arrow after the neighbours have been decoded, and a jump to a photo that has not.

![Time to move from one photo to the next](docs/img/perf-browse.svg)

### Video

**On screen.** 60 s of 1080p HEVC. Frame time sits on the refresh. No present was dropped; the selector skipped one video frame.

![Video frame pacing over 60 seconds of playback](docs/img/perf-video.svg)

**Audio against video.** 120 s of the same kind of clip. The error stays under one frame of a 30 fps video (33.3 ms). The selector discarded none of 3,600 frames.

![Audio/video error over 120 seconds of playback](docs/img/perf-av-sync.svg)

What is still slower than it should be: a full RAW decode takes 0.6–2.0 s behind the preview, and one of three timed Nikon NEF opens dropped a frame while that preview cross-faded to the full image. A 4K HEVC test clip played at about 22 fps on screen, with a 99th-percentile gap of 636 ms. The folder chart is stills only.

### On a Mac

The same harnesses on a MacBook with an Apple M5 and its built-in display at 60 Hz (2026-11-18, raw reports in
[`docs/perf/mac/`](docs/perf/mac/)).

| | |
|---|---|
| **0 dropped frames** | 60 s of animated soak: 3,599 frames, p99 16.85 ms on a 16.67 ms refresh, 0.18 ms of CPU per frame |
| **0 presents, 0.6 % CPU** | A still image sitting on screen for a minute |
| **28–50 ms** | A camera RAW's preview on screen (Sony ARW, Canon CR2 and CR3, Nikon NEF, Pentax DNG); the full-resolution decode follows in 0.26–0.49 s. A HEIC: 6 ms, then 55 ms |
| **Under 1.1 ms** | Arrow to a RAW that was decoded ahead, to the frame being presented; a jump to one that was not takes 53–64 ms |
| **1 dropped present in 3,595** | 60 s of 1080p HEVC on screen, p99 16.9 ms, worst gap 83.5 ms; the selector skipped 5 video frames. Audio/video error p99 11.0 ms |
| **1.7 ms** | List a folder of 3,000 photos; sort them by date taken in 0.2 ms |

![Time to first pixel on a Mac](docs/perf/mac/img/perf-first-pixel.svg)

![Moving through a folder on a Mac](docs/perf/mac/img/perf-browse.svg)

![Video frame pacing on a Mac](docs/perf/mac/img/perf-video.svg)

The scripted pan, the A/V drift trace and the app comparison are Windows harnesses only.

### Against Windows Photos and Media Player

Same machine, same sample files, timed from the screen (a grab is about 17 ms). These are cold launches: the clock starts when the app is opened, so they are not the 47–89 ms in-app preview times above.

**Opening.** Two launches each. The Sony RAW is about a tie (1,012 ms vs 976 ms). Photos is faster on the Nikon RAW (754 ms vs 957 ms), MediaViewer on the HEIC (373 ms vs 783 ms).

![Launch to a settled picture, MediaViewer and Windows Photos](docs/img/compare-open.svg)

**Panning.** With the mouse, MediaViewer updates the picture about every refresh (p50 16.7 ms). The slowest updates were 20–85 ms. The same wheel-and-drag did not move the picture in Photos, so Photos has no pan number here.

![Mouse-drag pan, MediaViewer and Windows Photos](docs/img/compare-pan.svg)

**Video.** On a 30 fps test clip both apps ran at 27–28 fps with the same slow gaps (p99 167 ms each, in two runs: the same gap in both players points at the screen grab, not the apps). On a 4K HEVC clip MediaViewer averaged 22 fps; Media Player stayed on a single frame for the whole sample, so it has no playback number for that file.

![Video playback gaps, MediaViewer and Media Player](docs/img/compare-video.svg)

Every chart is re-measured and redrawn by one command, `python tools/perf/regenerate.py`, from the app's own harnesses; the reports it reads are in [`docs/perf/`](docs/perf/). See [the performance suite](docs/DEVELOPMENT.md#performance-suite-regenerating-the-readme-charts).

---

## Built for browsing a real dump

- **Everything in one folder.** JPEG, PNG, BMP, GIF, TIFF, WebP, HEIC, AVIF, ICO, camera RAW (CR2, CR3, NEF, ARW, DNG)
  and MP4, MOV, MKV, WebM, AVI, TS, MTS and MPG video open in the same window on the same canvas.
- **RAW+JPEG and Live Photo pairs are one entry**, one arrow-key stop, badged RAW or LIVE. Copy, move and delete act on both files.
- **Filmstrip and gallery.** A virtualised filmstrip on a persistent thumbnail cache; `G` opens a full grid.
- **Nested folders as tiles.** Child folders show with covers and counts, a path bar stays on screen, and
  `Ctrl+Up` goes up and returns to the folder you left. `Ctrl+Left` / `Ctrl+Right` hop to the neighbouring folder.
- **Folder tree** (`Ctrl+Shift+E`) and sort by name, date modified, size, type or EXIF date taken.
- **Fit, fill, 100 %, or any zoom.** Wheel zoom toward the cursor with springy, physical-feeling pan and zoom.
- **Animated GIF, APNG and WebP** play on the same frame clock.
- **As many windows as you like.** `Ctrl/⌘+N` opens a new window, from the File menu or the Dock too.
- **Light or dark.** Follows the system appearance on Windows and macOS, or the theme you pick; the space around your photos and videos follows it too.

| Gallery | Frame-time overlay (`F3`) |
|---|---|
| ![Gallery of photos, a clip and camera RAW on a Mac](docs/img/mac-gallery.jpg) | ![Live frame-time overlay over a Nikon RAW](docs/img/frametime-overlay.png) |

## Keyboard-complete

Every action has a key, and `?` shows the full list, generated from the same command table the app runs.
Arrow keys or `A`/`D` browse, `Space` advances, `Insert` marks, `F7`/`F8` copy or move marked files to a folder,
`Delete` sends to the Recycle Bin, `F11` goes fullscreen, `F5` starts a slideshow. Cull a card on the keypad: `0`–`5` rate,
`6`–`9` colour-label and `X` rejects, in the XMP that Lightroom and Bridge read, then View ▸ Show just the picks or one colour. Every key can be remapped in Settings (`Ctrl+,`).

**Pick the keeper from a burst.** `|` puts the previous frame beside the current one under one linked
camera (pan and zoom move both), and `P` pins a reference, so every frame you walk to is judged against that
one pick. `Esc` unpins, then closes the compare.
In fullscreen, where the toolbar is hidden, every rating, label or reject flashes on the photo
for a moment, and `O` adds a live RGB histogram with the share of clipped highlights and crushed shadows.
`Shift+G` lays the marked frames (or the current one and its neighbours) side by side, up to nine:
the arrows move the focus, and `X`, the stars and labels act on the focused frame.
`Shift+P` lights the sharp edges in green (focus peaking) or shows one colour channel at a time, and
`C` pressed twice holds the clipping warning steady instead of blinking.

## Video that lives with your photos

Hardware-accelerated decode on the same surface as your photos. H.264, HEVC, VP9, AV1 and MPEG-2 (and Apple ProRes on the Mac),
including 10-bit HDR clips mapped to SDR. Audio is the master clock, so lips stay in sync. Seek, frame step (`,` `.`), speed
0.25x-4x, A-B loop, resume where you left off, and media keys. `;` plays a Live Photo's motion and returns to the still.
The transport floats over the video and gets out of the way after a moment of playback; any movement brings it back.

## Music and documents, when you want them

- **MP3 and M4A** play with their cover art.
- **PDF, Word (DOCX) and PowerPoint (PPTX)** open page by page, slide by slide. The wheel or trackpad scrolls the page and turns to the next one at the edge;
  `Ctrl+PageUp` / `Ctrl+PageDown` jump a page, and `Ctrl/⌘`+wheel or a pinch zooms.
- **A page sidebar.** Hide the filmstrip (`T`) and a strip of page thumbnails runs down the side, like Preview's: click page 250
  to go straight there. `Shift+T` hides it.
- **Open in your usual app.** On a document, the Edit button becomes *Open in &lt;app&gt;*, with every app that can open it one click away.
- **Your camera folders stay clean.** Audio and documents are hidden in folders until you switch them on in
  **Settings → File types**; a file you open directly always shows. MediaViewer offers to open them, and never makes itself their default app.

## Know your shot

`I` opens a metadata pane: a summary card, a searchable tree of every EXIF, IPTC and XMP tag, and a per-stream inspector
for clips. `O` overlays camera, exposure and date on the image, `Shift+O` draws autofocus points, and `Shift+I` is a
one-pixel colour eyedropper (`Ctrl+C` copies the value). A file that says it was made by an AI tool gets a small
**AI** badge in the corner (hover to see which tool and why); switch it off in **Settings → Viewer**.

Before you share a photo, the summary card lists **what the file reveals**: where it was taken, camera and lens serial
numbers, owner and creator names, edit history and file paths, AI prompts, Content Credentials signer, and a hidden
thumbnail that still shows what you cropped out. Remove a row from the file itself, or **Save a copy without these**:
a new file beside the original, which is left untouched.

## Colour done right

Images are converted from their embedded ICC profile through a linear working space to sRGB. A tagged image is
never assumed to be sRGB, and camera JPEGs are never tone-mapped. HDR video is mapped to SDR.

---

## Edit without touching the original

**Edit image / Edit video** in the command bar (or `Enter`) opens a docked Edit workspace beside the picture.

- **Lossless rotate and flip** for JPEGs, with no re-encode. **Crop** with aspect presets, and **straighten**.
- **Colour adjustments**: exposure, contrast and white balance. They are non-destructive, with a before/after view.
- **Every metadata tag is editable**: date taken, location, and any EXIF, IPTC or XMP tag can be changed or removed, with a byte-exact Revert.
- **Export** writes a new file with the metadata carried over. RAW, HEIC and video edits go to an XMP sidecar.

## Cut video in seconds

- **Video Editor.** *Edit video* opens the clip in its own window, with a timeline of thumbnails and a waveform. It offers Split, Delete, Set in, Set out and Undo. Export is either instant keyframe cuts or frame-accurate cuts on the GPU encoder.
- **Trim, extract and remux.** Lossless trims on keyframes or frame-accurate ones, a frame as PNG or JPEG, the audio track (copy, WAV or FLAC), a range as GIF or WebP, and MP4 ↔ MKV.
- **Every result is a new file** beside the clip.

---

## Find anything by describing it

The optional **Local search** add-on reads your library the way you remember it. Type what you are looking for
("guy on a skateboard", "dog barking", "happy birthday") and get the photos and the exact moments in videos.
All of it is computed on your computer; nothing is uploaded.

- **Pictures and video frames** use OpenAI CLIP: ViT-B/32 (*Fast*) or ViT-L/14 (*High*), picked for your hardware. It runs with NVIDIA acceleration on Windows and Core ML on Apple silicon. Every photo and sampled frame is indexed once in the background, so a search reads the index and never re-scans your files.
- **Sound and speech.** An optional **Sound** piece indexes what videos sound like (LAION CLAP) and what is said in them (Whisper).
- **Words in the picture.** A sign, a poster or a shirt that says "suited and booted" is found by those words: your computer's own text recognition reads every photo once.
- **Narrow it as you type:** `-beach` leaves something out, `video` or `is:photo` picks a kind, `in:2024` or `before:2025` limits the date the photo was taken, `rating:4+`, `label:red`, `iso:1600+` or `f:1.8` pick by your marks and the exposure, and quotes find words that are said, written in a chapter or subtitle, or shown in the picture.
- **Live Photos move.** The few seconds of motion beside a Live Photo are searched too, and open at the moment that matched.
- **Jump straight to the moment.** `Ctrl/⌘+F` searches, `Ctrl/⌘+Shift+F` finds similar, and `N` / `Shift+N` walk the matching moments in a clip.
- **Your cloud folders too.** Folders on OneDrive or iCloud Drive are indexed, online-only files included if you let it fetch them.
- **Move house without re-indexing.** Export the index to one file and import it on another computer, or after moving a library to a NAS. Thumbnails and People go only if you tick them.
- **New photos show up on their own.** Indexed folders are watched on Windows and macOS, so a photo you add, move or delete is picked up without waiting for the next full walk. Network shares are watched too, and walked every 15 minutes as well in case a change slipped past.
- **Kind to a flaky NAS.** A share that drops off the network mid-walk no longer loses index rows: what the walk found is indexed, and nothing it didn't reach is forgotten.
- **Each photo read once.** The words in a picture are read in the same pass as the picture itself, once instead of twice, which matters on a hard disk or a NAS. A clip's length is known from the first, quick pass.
- **You can see it working.** Settings shows each folder's progress, the pass that is running, and a Rescan that says what it is doing.
- Pieces install separately: Core about 1.2 GB, Sound about 1 GB, People about 40 MB, and at most 5 GB in all. On a Mac, Local search needs Apple silicon.

**How well it finds things.** Measured on a 25,000-photo library of captioned COCO photos, the size of a real camera roll, with the setting you get out of the box. Every result is checked against the photo's own captions. The raw report is [`docs/perf/search.json`](docs/perf/search.json).

![Local search accuracy on a 25,000-photo library](docs/img/search-accuracy.svg)

Search for something your library does not have and you mostly get no near misses: it lists what you searched in, newest first, instead of a ranking of the least-bad matches. The exception is text CLIP recognises: "qwerty" finds keyboards and "314159" finds numbers, and some placeholder text such as "lorem ipsum" still returns photos.

### People

An optional, deletable **People** piece finds faces (YuNet) and groups them into people (AdaFace).

- **Name someone once**, then search "Anna" or "videos of Anna", or click their card to see every photo and clip they are in.
- **Only faces you could recognise** start a person, so the list is the people in your life, not every blurry face in the background of a clip.
- **Tidy it in seconds.** People live in **Settings → Local search → People**: rename on the card, select several and merge duplicates, or open a person's faces to check who is who.
- **Corrections that stick.** Answer *Yes* or *Not them* on a face, move it to someone else, or name the unknown faces it is surest about first, and every answer can be undone. *Refine* and *Merge duplicates* show what they will change before they do it. In a held-out test on a real library, 519 of the first 600 one-click suggestions were right and none was wrong.
- **Scope it** to the folder you are in, with or without its subfolders.

### Timeline, On this day and trips

- **Your index by date.** `Ctrl+Shift+T` (`⌘⇧T` on a Mac) opens the indexed library by year, then month, then day. Each has a count and a cover picked from its best-rated shot. The arrow keys move, `Enter` opens that day in the viewer, and `Esc` goes back up. Anything without a trustworthy capture time is kept together under **No date**.
- **On this day.** The same day in earlier years, at the top.
- **Trips.** Runs of days away from home, found from where your photos were taken. "Home" is simply where most of them are. Each trip is named from its places and dates (with the Places add-on) and is worked out on this computer, never online.

### Your Mac Photos library

On a Mac, Local search can also search your **Photos library**, iCloud Photos included.

- It reads what is already on the Mac and never changes the library. Opt in and it will also download iCloud-only videos, one or two at a time, so their moments, sound and faces are searchable too.
- **Browse it like a folder.** Once added, the library opens from the folder tree, the welcome screen or **File → Open Photos Library**, and `⌘E` shows the photo in Photos.
- **Back up every original** into year and day folders on a drive or a NAS, iCloud-only ones downloaded for it and edited photos saved as their untouched original. Every copy is verified, a run only copies what is new, and a NAS that remounts under a new name or drops off the network mid-run picks up where it left off.

## On your iPhone and iPad

**MediaViewer for NAS** is the phone half. Your computer indexes the library, your server keeps it, and the
phone carries a copy of the index, so search runs on the phone itself: on a plane or out of signal, results
and small thumbnails still come up, and the photos and clips stream from home when you are back online.

| Search, on the phone | The photo, from your server | Folders as they are on disk | The smallest iPhone |
|---|---|---|---|
| ![Search for "dog on a beach" on an iPhone](docs/img/phone-search.jpg) | ![A photo open on an iPhone with the filmstrip underneath](docs/img/phone-viewer.jpg) | ![The sample library's folders on an iPhone](docs/img/phone-folders.jpg) | ![Search for "bridge at night" on an iPhone 17e](docs/img/phone-small-search.jpg) |

- **Search the way you do on your computer.** By meaning ("dog on a beach", "snow in the mountains"), words on a sign or a menu, words said in a clip (which plays from that moment), the people you named, place, date, camera and file name. Sound search ("dog barking") is a one-time download on Wi-Fi.
- **Browse it as it is.** Your whole library by date, or folder by folder as it is on the server, each folder a tile of what is inside. All media shows On this day and your trips under the folders, and groups everything by year, month or day with a scrubber down the side, all worked out on the phone. Photos full screen with pinch, swipe and a filmstrip; clips open at the moment that matched.
- **Clips the phone can't play still play.** MP4 and MOV play as they are, and so do camcorder MTS and M2TS with H.264. Your server converts the rest (MKV, WebM, AVI, MPG, MPEG-2, HEVC in a transport stream) on its hardware encoder as you watch: on a Mac, 5.6–7.4 times real time for 1080p; on a Windows PC with NVENC, the first frame of a 1080p AVI or MKV in 0.57–0.75 s and a seek in 0.36–0.53 s.
- **Share and save.** Send a photo or clip anywhere from the share sheet, or save a copy to Photos.
- **Yours, on your own hardware.** No account, no cloud, no subscription, no data collected. The phone pairs by scanning a code on your computer and checking a code on both screens; every connection is encrypted end to end, and the app checks it is your server before it asks for anything. Hand someone a guest code that lasts as long as you choose, and *Forget this library* removes everything the app kept.
- **Try it without a server.** Enter the code `SAMPLE` and a public-domain sample library of 44 photos and 3 clips opens, searched on the phone by the same model as a real library.

**How quick.** On the sample library in the iOS Simulator on an M5 Mac, from the last key typed to the answer on screen: 128–207 ms on an iPhone 18 Pro Max, 110–271 ms on an iPhone 17e. The search itself is 4.2 ms of that. These are Simulator numbers; a phone's are still to be measured.

iPhone and iPad, iOS 18 or later. In testing on TestFlight; coming to the App Store.

## Your own server: a NAS or the computer you have

Phones and other computers reach your library through a small MediaViewer service. It runs on the Mac or PC
you already leave on (a package for Synology NAS is coming), and the optional **Phone access** add-on sets it
up from Settings.

- **One guided setup.** Choose the folders to share, get a free DuckDNS name, and the router's port is opened and kept open for you. Scan the code with your phone and it is done. It starts at login, with no administrator rights.
- **Reach it from anywhere.** One forwarded port, encrypted end to end, never a file share opened to the internet. Without a public address, a relay you run yourself on a small rented server carries it, sealed so the relay can't read it.
- **Your other computers too.** **Connect to a Server…** (the File menu on a Mac, the folder tree on Windows) pins the server's folders at the top of the folder tree, read-only. Measured through the service over loopback on one Mac: a 12-megapixel photo's first picture in 79–88 ms, its full resolution in 139–155 ms, the next one you arrow to in 56–60 ms (78–87 ms if it wasn't fetched ahead). The same over loopback on the Windows PC above: 131–143 ms, 217–229 ms, 76–78 ms (93–96 ms).
- **Combine your drives.** Keep each drive separate, or mirror, span or stripe them (and, on Windows, parity) with the system's own tools, AppleRAID or Storage Spaces.
- **People at home.** Add the people in your house with a role each (view, change or admin), and share folders with them over the home network as an encrypted file share with no guest access.
- **Always in reach.** A menu-bar (or notification-area) item shows the server running, the phones connected and what they used today, and pauses or resumes it in one click.

This is new. It hosts on a Mac and on a Windows PC: on Windows the service, its relay, the router's port (UPnP), a striped Storage Spaces pool and streaming to a paired iPhone have run for real. DuckDNS and the home share pass their tests against stand-ins, still to be run on real accounts and networks.

## Import: off the card, verified

The optional **Import** add-on copies a card or folder into your library.

- **Three questions:** where to, what to import, how to organise. Everything else waits under *More options*.
- **Nothing twice.** It skips what is already there by content, and verifies every copy by reading it back.
- **At network speed.** Copies keep several requests in flight, so importing straight to a NAS runs as fast as the link allows.
- **Sorted for you** into dated folders, keeping RAW+JPEG and Live Photo pairs together.
- **Unplug-proof.** It resumes after an unplug, can back up to a second drive, and ejects the card when it is done.
- **Find duplicates** anywhere in a folder and its subfolders by content, not name. Open each copy or move extras to the Recycle Bin / Trash; the last copy is always kept.

## Driftwire: send to the computer next to you

The optional **Driftwire** add-on sends photos, video and audio to another MediaViewer nearby.

- **Pick, then send.** Shift-click a run of photos in the gallery and press *Send*, or drag them straight out of the grid.
- **Type the code the other screen shows.** Nothing moves until you have typed it and the person on the other side accepts.
- **Verified copies.** Every file is checked as it lands and read back before it appears; a cancelled or dropped send leaves nothing half-written, and your originals stay where they are.
- **Wi-Fi or Bluetooth, and it keeps going.** A send starts on whichever is there and moves to Wi-Fi the moment both computers are on one network. If Wi-Fi drops or Bluetooth goes out of range, it picks up where it was within seconds, with no new code and nothing sent twice; turn on *Continue over the internet if Wi-Fi drops* and it carries on over the internet instead. No account, no cloud.
- **Or anywhere, with a code.** Turn on *Send and receive over the internet*, make a code and send it to someone: they paste it and the files come straight to you, no server in between. A code works once, for ten minutes. Behind a router that won't open a port, turn on the public DHT too and the code is just four words to read out.
- **Remember each other.** After a send, tick *Remember* on both computers and next time it's one click, no code, from anywhere. Each side keeps the other's key in the Keychain or Windows Credential Manager, and refuses loudly if it ever changes.
- **When nothing gets through directly,** it can go through another computer of yours, or a small relay server you run yourself, and stay sealed end to end: the computer in between passes the bytes on and can't read them.
- **Encrypted for the long run.** Every send is sealed end to end with a post-quantum handshake, so a recording made today cannot be opened later.
- **From a terminal, too.** *driftwire* brings the same sends to a terminal on Linux, macOS and Windows and talks to Driftwire in MediaViewer: the code shows in big digits, nothing is saved until you answer, and what happened stays in your scrollback. [One line installs it](#driftwire-on-the-command-line), with no MediaViewer needed.

## Enhance: sharper photos and video, cleaner sound, on this computer

The optional **Enhance** add-on writes a restored copy of what is on screen: a photo or an old phone clip at twice the size with the detail filled in, or the wind, hiss and room noise taken out of a voice memo, an interview or a clip's soundtrack.

- **Several photos into one.** Mark a bracket, a sweep or a focus series and merge it into an HDR photo, a panorama or a focus stack. Often you don't have to mark anything: Enhance notices the group from the photo you are on. Moving people are taken from one frame, RAW files are merged from their full range, and no model has to be downloaded.
- **Never the original.** The result is a new file beside it, `-enhance` in its name. Clean up just a clip's sound and its picture stays exactly as it was.
- **Up to 4K video and 100-megapixel photos.** Choose the same size with more detail, twice or four times the size; Enhance tells you how long is left. A photo keeps its date, place and camera details.
- **A choice of models.** Video comes with a quick model and a slower one that draws finer detail; photos with Sharpen & restore or Real-ESRGAN for detail, and more ways to restore them in Edit. Pick per kind, and switch whenever you like.
- **Only the model you ask for.** Each model is downloaded when you click for it, checked before it is kept, and runs on this computer. Nothing about your files is sent anywhere.
- **One key away.** `Ctrl+Shift+R` (`⌘⇧R` on a Mac) or the right-click menu opens Enhance on the file in front of you.
- **Settings that fit the file.** The sheet shows what the model can do for the item in front of you, and remembers how you like it.

## Themes and add-ons from anyone

- **Anyone can make an add-on.** One `.mvaddon` file, signed by the person who made it. Drop it on MediaViewer, or use
  **Settings → Add-ons → From others** to install from a file or a link.
- **Nineteen themes built in.** Dark, Light, Midnight, Cyberpunk, Retrowave, Forest, Starfield, Terminal, Organs, Ume, GPT, Claude, Cute, Eclipse, Porcelain, Arcade, Blueprint, Monolith and Yoyo are in Settings → Appearance with nothing else installed. A theme colours the whole window, the welcome screen and the space around your photos and videos included. Grounds run from rain, stars, fireflies and petals to embers, sparkles, a circuit and a slow drift, behind the bars, the panes and the welcome screen. A few stay still. Default still follows the system, and a photo's colour is never changed.
- **Themes, key layouts and settings.** Colours, a typeface and how round and roomy the bars and panes are; a key layout for the hands you already have (a Vim layout ships as an example), with one click back to the defaults; and an add-on's own page in Settings. A theme dresses the app and never touches your photos' colour.
- **Commands from a script.** An add-on can bring its own keyboard commands, written in Lua and run in a sandbox on a thread of its own, so a slow or broken one is stopped and the viewer carries on. It reaches only what it asked for when you installed it.
- **Safe to try.** You see who signed it and what it is before it installs, only its original publisher can update it, and an add-on from another maker never gets network access.
- **Make your own in five minutes** with a single-file Python tool and a guide: [docs/ADDONS.md](docs/ADDONS.md). Your add-on is yours to licence however you like.

All add-ons install from **Settings → Add-ons**, are verified at every start, and are removable at any time. Nothing of them is installed or read until you ask. When an add-on updates while it is running, MediaViewer offers a restart and puts you back where you were; it never forces one.

---

## At home on Windows and macOS

- **Native on both.** Direct3D 11 and WinUI on Windows, Metal and SwiftUI on the Mac, on one shared core. Not a web view, not a port.
- **Explorer thumbnails** for HEIC, AVIF and RAW, and a **Spotlight importer** and **Quick Look** on the Mac.
- **Recent folders** on the home screen, in the jump list and the Dock.
- **Taskbar and Now Playing media controls**, drag-out, copy path or edited image, the Share sheet, and single-window open.

## Trustworthy by design

- **Your originals are never modified.** Browsing is read-only; edits write new files or an XMP sidecar.
- **Nothing about your files leaves the machine.** Search, faces and indexing run locally. Telemetry is opt-in and off by default. Crash reports are captured
  locally, scrubbed of paths, filenames and your username, and never sent without asking.
- **No codec packs.** Decoders are bundled; you never need the Store HEVC extension.
- **Installs per user**, with a public installer and a background updater. It never takes over your file associations.
- **Stable or preview updates.** Updates follow stable releases by default. **Settings → Update channel → Preview**
  also installs signed preview builds as they are published; switching back to Stable keeps the installed version
  until a newer stable release arrives.
- **Hardened decoding.** A corpus of broken files and per-decoder fuzzers run in CI, documents included.

## Coming next

| Soon | |
|---|---|
| **MediaViewer on a Synology NAS** | The same service as a Synology package, so the NAS serves your phones with your computer switched off ([docs/design/28](docs/design/28-driftwire.md)) |
| **Back up your phone** (iPhone 1.1) | Your iPhone's photos and videos copied to a folder on your server while the app is open on Wi-Fi, each one checked on arrival, nothing on the server ever replaced ([plan](docs/plans/mobile.md)) |
| **Search from Final Cut Pro** (Mac) | A MediaViewer Search panel inside Final Cut Pro that uses your Local search index, so you can drag the matching moments straight into an event or the timeline. It is off until you turn it on under Local search ([docs/design/23](docs/design/23-nle-search.md)) |
| **More from add-ons** | Add-ons that bring settings pages, commands, keymaps and whole screens, as sandboxed scripts with no network access ([docs/design/25](docs/design/25-open-addons.md)) |
| **Voice search** (optional add-on) | Speak the query to Local search. Speech runs on-device ([docs/design/19](docs/design/19-voice.md)) |
| **Video Editor, several clips** | Several clips on one timeline, zoom and dissolves ([docs/design/21](docs/design/21-video-editor.md)) |
| **Editor add-on** (optional) | Colour grading, multi-track editing, titles and captions, an audio mixer and delivery presets ([docs/design/22](docs/design/22-editor-addon.md)) |
| **Explorer details** | Explorer's Details-pane properties and tab-grouped windows |
| **Linux** | MediaViewer on Linux: its own GPU surface on Wayland, hardware video decode and a native desktop app ([plan](docs/plans/linux.md)) |

## From source

Building needs Visual Studio 2022, CMake 3.28+, vcpkg and the .NET 8 SDK. The first configure builds FFmpeg and takes a while. Commands, tests and the macOS recipe are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

```powershell
git clone https://github.com/longtimeno-c/mediaviewer
cd mediaviewer
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
.\build\bin\Release\mediaviewer_lab.exe C:\path\to\photos
```

Reproduce every chart above with `python tools/perf/regenerate.py` (about 15 minutes on a quiet machine; `--list` shows what it needs).

## Licence

GPL-3.0-or-later, see [LICENSE](LICENSE) and [NOTICE](NOTICE); the reasoning is in [docs/design/11-licensing.md](docs/design/11-licensing.md).
Copyright (C) 2026 longtimeno-c. Copies and forks must keep the copyright notices, `LICENSE`, `NOTICE` and the
in-app legal notices; they may charge for it, as the GPL allows. Please do not present a fork as the original MediaViewer.
Bundled libraries and their licences are listed in [THIRD-PARTY.md](THIRD-PARTY.md).
Screenshots use CC0 sample files from [raw.pixls.us](https://raw.pixls.us) and libheif, and the sample library's CC0 and public-domain pictures from Wikimedia Commons ([sources](tools/ios/sample-library/SOURCES.md)).
