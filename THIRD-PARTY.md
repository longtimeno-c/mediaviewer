# Third-party components

MediaViewer is licensed **GPL-3.0-or-later** ([LICENSE](LICENSE), [NOTICE](NOTICE)). It was
settled as GPL-2.0-or-later in PR 1 and moved to GPL-3.0-or-later on 2026-09-25. Both decisions are recorded, with
reasoning, in
[docs/design/12-decision-log.md](docs/design/12-decision-log.md) and
[docs/design/11-licensing.md](docs/design/11-licensing.md).

The short version: the Microsoft Store is not a distribution requirement, so Exiv2 is
used under the GPL rather than bought commercially, and FFmpeg, libheif, libde265 and
LibRaw all become trivially compliant at the same time.

This file is generated as part of the build and shown in the About dialog. It lists
**everything currently linked**, not everything the plan intends to link — entries are
added by the PR that adds the dependency.

## Currently linked (PR 8 — the v1 release set)

| Component | Version | Licence | Linkage | Notes |
|---|---|---|---|---|
| [Dear ImGui](https://github.com/ocornut/imgui) | 1.92.8 | MIT | Static | Present lab and the F3 debug overlay only. Never shipped chrome (D1). |
| [OpenVINO Open Model Zoo open-closed-eye-0001](https://github.com/openvinotoolkit/open_model_zoo/tree/master/models/public/open-closed-eye-0001) | 2022.1 | **Apache-2.0** (Copyright Intel Corporation) | Weights **compiled in** (`src/edit/eye_state_weights.inc`) | The Faces tool's *Eyes closed*: whether each eye is open (docs/design/20). Generated from the published ONNX file by `tools/eyes/export_eye_state.py`, which checks its SHA-384. |
| [Catch2](https://github.com/catchorg/Catch2) | 3.16.0 | BSL-1.0 | Static, tests only | Not in a shipped binary. |
| [libjpeg-turbo](https://github.com/libjpeg-turbo/libjpeg-turbo) | 3.2.0 | IJG / BSD-3 | Dynamic (vcpkg x64-windows) | JPEG decode. |
| [libspng](https://github.com/randy408/libspng) | 0.7.4 | BSD-2 | Dynamic (vcpkg x64-windows) | PNG decode. APNG frames are walked by MediaViewer and decoded by libspng. |
| [giflib](https://sourceforge.net/projects/giflib/) | 6.1.3 | MIT | Dynamic (vcpkg x64-windows) | GIF decode, still and animated (PR 6). |
| [libwebp](https://chromium.googlesource.com/webm/libwebp) | 1.6.0 | BSD-3 | Dynamic (vcpkg x64-windows) | WebP decode, still and animated, via libwebpdemux (PR 6, brought forward from PR 7). libwebpmux is linked into the test binary only. |
| [Little CMS (lcms2)](https://github.com/mm2/Little-CMS) | 2.19.1 | MIT | Dynamic (vcpkg x64-windows) | ICC → sRGB for the v1 8-bit display path (precomputed LUT; sRGB-in-effect profiles copy through). No tone-map on display-referred sources (D6). |
| libsharpyuv | 1.6.0 | BSD-3 | Dynamic (vcpkg x64-windows) | Transitive, via libwebp. |
| zlib | 1.3.2 | Zlib | Dynamic | Transitive, via libspng. |
| [SQLite](https://sqlite.org) | 3.53.4 | Public domain | Dynamic (vcpkg x64-windows) | Thumbnail cache index (PR 4). Public domain, so linkage is not a licence question. |
| **[FFmpeg](https://ffmpeg.org)** (avcodec, avformat, avfilter, avutil, swresample, swscale) | 9.0.1 | **LGPL-2.1+** | **Dynamic (DLL)** | Video demux and decode on D3D11VA (PR 5). PR 13 / 14: stream-copy trim, remux and extract, and re-encode only on **hardware** encoders (NVENC / Quick Sync / AMF / Media Foundation; VideoToolbox on macOS) — no x264 / x265, no software HEVC or AAC encoder; libwebp for clip → WebP. Configured without `--enable-gpl` / `--enable-nonfree`; `tools/licence-check.ps1` reads the configure string from the built DLLs and the feature list from the manifests. |
| [dav1d](https://code.videolan.org/videolan/dav1d) | 1.5.4 | BSD-2 | Dynamic (vcpkg x64-windows) | Transitive, via FFmpeg: AV1 software fallback. |
| [nv-codec-headers (ffnvcodec)](https://github.com/FFmpeg/nv-codec-headers) | 13.0.19.0 | MIT | Headers only; the NVIDIA driver is loaded at run time | Via FFmpeg's `nvcodec` feature: NVENC for PR 13's frame-accurate re-encode. Nothing of NVIDIA's is shipped. |
| [AMD AMF headers](https://github.com/GPUOpen-LibrariesAndSDKs/AMF) | 1.5.2 | MIT | Headers only; the AMD driver is loaded at run time | Via FFmpeg's `amf` feature: AMF for PR 13's re-encode. |
| [oneVPL (libvpl)](https://github.com/intel/libvpl) | 2.17.0 | MIT | Dynamic, via FFmpeg | Via FFmpeg's `qsv` feature: Quick Sync (`h264_qsv`) for PR 13's re-encode; the Intel runtime comes with the driver. |
| [Crashpad](https://chromium.googlesource.com/crashpad/crashpad) (client, util, mini_chromium base) | vcpkg 2026-07-02 | **Apache-2.0** (mini_chromium: BSD-3) | Client **static** in `mediaviewer_lab`; `crashpad_handler.exe` shipped as a **separate program** beside it | Out-of-process crash capture (PR 7, docs/design/13 Part 2). No upload URL; dumps are scrubbed locally before any send could be offered. **Licence note:** Apache-2.0 is compatible with GPL-3.0 but not GPL-2.0-only. The app is now GPL-3.0-or-later (docs/design/12, 2026-09-25), so statically linking the client is compatible outright. (Before that move a distributed binary was conveyed under GPL-3.0 terms via the "or later" — docs/design/12, 2026-09-14.) |
| .NET 8 / runtime libraries | 8.0 | MIT | Framework-dependent | Hosts the WinUI chrome island via hostfxr. Interop assembly too. Self-contained ships in PR 8. |
| [Windows App SDK / WinUI 3](https://github.com/microsoft/WindowsAppSDK) | 2.4.0 | MIT | Framework package | Command bar chrome in a `DesktopWindowXamlSource` island. Not the canvas. Runtime must be installed on the machine (unpackaged). |
| Windows SDK (D3D11, DXGI, DirectComposition, MMCSS, TraceLogging, D3DCompile) | 10.0.26100 | Microsoft SDK licence | OS import libraries | — |
| [Cozette](https://github.com/the-moonwitch/Cozette) | 1.30.0 | MIT | Bundled TTF | Empty canvas and chrome labels. Bitmap terminal face (Proggy/Dina lineage); `CozetteVector.ttf` for WinUI. Licence: `assets/fonts/LICENSE-Cozette.txt`. |
| [libtiff](https://libtiff.gitlab.io/libtiff/) | 4.7.2 | libtiff (BSD-like) | Dynamic (vcpkg x64-windows) | TIFF and ICO decode (PR 7). |
| **[libheif](https://github.com/strukturag/libheif)** | 1.23.2 | **LGPL-3** | **Dynamic (DLL)** | HEIC/HEIF decode (PR 7). vcpkg `default-features` OFF: the port's `hevc` feature is x265 **encode**, which docs/design/11 forbids. |
| **[libde265](https://github.com/strukturag/libde265)** | 1.1.1 | **LGPL-3** | **Dynamic (DLL)** | HEVC **decode** for libheif. A hard dependency of the port, not a feature, so HEIC decode does not pull x265. |
| [libavif](https://github.com/AOMediaCodec/libavif) | 1.4.2 | BSD-2 | Dynamic (vcpkg x64-windows) | AVIF still and animated (PR 7), on dav1d. |
| **[LibRaw](https://www.libraw.org/)** | 0.22.2 | **LGPL-2.1** | **Dynamic (DLL)** | Camera RAW (PR 7): embedded preview first, then the full decode. No GPL demosaic pack. |
| **[Exiv2](https://exiv2.org)** | 0.28.8 | **GPL-2.0** (upstream is "or later", so it combines with the app under GPL-3.0) | **Dynamic (DLL / dylib)** | Metadata read (PR 9); PR 12 adds writes. vcpkg features `bmff`, `png`, `xmp`. |
| [Brotli](https://github.com/google/brotli) | 1.2.0 | MIT | Dynamic (vcpkg x64-windows) | Transitive, via Exiv2's `bmff` feature. |
| [Expat](https://libexpat.github.io/) | 2.8.3 | MIT | Dynamic (vcpkg x64-windows) | Transitive, via Exiv2's `xmp` feature. |
| Microsoft OpenMP runtime | MSVC toolset redist | Microsoft redistributable terms | Dynamic, Windows | `vcomp140.dll` is copied from the Visual C++ redist alongside LibRaw; parallel RAW decoding does not require a separate runtime install. |
| [libyuv](https://chromium.googlesource.com/libyuv/libyuv/) | 1916 | BSD-3 | Dynamic (vcpkg x64-windows) | Transitive, via libheif/libavif. |
| [liblzma (xz)](https://tukaani.org/xz/) | 5.8.3 | 0BSD | Dynamic (vcpkg x64-windows) | Transitive, via libtiff. |
| [FreeType](https://freetype.org) | 2.14.3 | **FTL** (FreeType License; dual FTL OR GPL-2.0-or-later, taken under the FTL, which combines with GPL-3.0) | vcpkg (Windows DLL, macOS static) | Draws the text of DOCX pages (docs/plans/audio-and-documents.md §2.5). No optional features. The FTL asks that the documentation credit "The FreeType Project": this line does. |
| [HarfBuzz](https://harfbuzz.github.io) | 14.4.0 | MIT ("Old MIT") | vcpkg (Windows DLL, macOS static) | Shapes the text of DOCX pages. No optional features. |
| [Velopack](https://github.com/velopack/velopack) | 1.2.0 | MIT | Managed assembly + `Update.exe` beside the app | PR 8 updater: versioned folders, delta packages, staging, rollback (docs/design/13 Part 1). |
| [BouncyCastle.Cryptography](https://github.com/bcgit/bc-csharp) | 2.7.0 | MIT (Bouncy Castle) | Managed assembly | Ed25519 verification of the signed update manifest (PR 8). The signature check runs before anything from the channel is trusted. |
| [BLAKE3](https://github.com/BLAKE3-team/BLAKE3) | 1.8.7 | **CC0-1.0** (dual CC0-1.0 OR Apache-2.0; taken under CC0) | vcpkg (Windows DLL, macOS static); static in the Linux `driftwire` | Content hashes for verified copies: F8 across volumes and the Import add-on (Milestone G, docs/design/18). CC0 was chosen when the app was GPL-2.0-or-later, where Apache-2.0 alone does not combine; the choice stands. |
| [libsodium](https://libsodium.org) | 1.0.22 | ISC | vcpkg (Windows DLL, macOS static); static in the Linux `driftwire` | Ed25519 check of signed add-on manifests and SHA-256 of add-on files (docs/design/18 "Signed, verified, then loaded"). |
| [QR Code generator library](https://www.nayuki.io/page/qr-code-generator-library) (Project Nayuki) | algorithm, 2026 | MIT | **Source**, adapted in `src.managed/Shared/QrCode.cs` (Local search's Windows chrome) | The Phone access card's pairing QR on Windows: byte mode and error correction M only. Copyright (c) Project Nayuki; the notice is in the file. The Mac draws it with Core Image. |
| [BoringSSL](https://boringssl.googlesource.com/boringssl) | 0.20260813.0 | Apache-2.0 | vcpkg, static on both (the Windows overlay triplet makes it static); in Driftwire's shared protocol library (`mv_wire`, with the relay) and `mv-driftwire-relay` only | The Tunnel looking like HTTPS (docs/plans/driftwire-tls-spike.md): TLS 1.3 with a browser's ClientHello to the person's own relay server, and the relay's TLS port. Its Apache-2.0 notice ships with the add-on. |
| [Lua](https://www.lua.org) | 5.4.8 | MIT | **Static**, vendored in `third_party/lua` (both platforms) | The sandboxed runtime for add-ons from other makers (docs/design/25 §9 A, PR 57). The interpreter only: no JIT exists in Lua, and the `io`, `os`, `package` and `debug` libraries and the stand-alone tools are not compiled in. Small local changes for the sandbox's limits (the watchdog's checks; no finalizers or weak tables) are listed in `third_party/lua/VENDOR.txt`. Licence: `third_party/lua/LICENSE`. |

## macOS (MediaViewer.app, PR 20)

The Mac app decodes with the same libraries as Windows. FFmpeg, libheif, libde265 and
LibRaw ship as separate dylibs in `MediaViewer.app/Contents/Frameworks` and are never
linked statically. `tools/mac/macpack.py` fails the bundle if any reference points outside it.
This file and `LICENSE` are copied into `Contents/Resources`. Mac-only additions:

| Component | Version | Licence | Linkage | Notes |
|---|---|---|---|---|
| [Sparkle](https://sparkle-project.org) | 2.9.6 | MIT | Dynamic framework (`Contents/Frameworks/Sparkle.framework`) | Updates (docs/design/13). Pinned by SHA-256 in `cmake/darwin-app.cmake`; linked only when the build has an EdDSA public key. |
| [dmgbuild](https://github.com/dmgbuild/dmgbuild) | 1.6.7 | MIT | Build tool only | Builds the first-install disk image. Not in a shipped binary. |
| [LLVM OpenMP runtime](https://openmp.llvm.org/) | LLVM 19.1.7 release sources, built by `tools/mac/build_libomp.py` for macOS 14.0 | Apache-2.0 WITH LLVM-exception; legacy notices included | Dynamic, macOS | Bounded parallel LibRaw processing. Bundled in Frameworks; full notices in `llvm-openmp.txt` in Resources (source: `assets/licenses/llvm-openmp.txt`). |

## Linux (the present lab, Linux PR 1)

The Linux lab (docs/plans/linux.md) links the same Dear ImGui (its OpenGL 3 backend) and the
system's display libraries; it ships no codec yet. Linux-only additions:

| Component | Version | Licence | Linkage | Notes |
|---|---|---|---|---|
| [wayland-protocols](https://gitlab.freedesktop.org/wayland/wayland-protocols) (xdg-shell, presentation-time, viewporter, fractional-scale-v1, xdg-decoration-unstable-v1) | 1.45 | MIT | Static: XML vendored in `tools/linux/protocols`, compiled from `wayland-scanner` output | Each file keeps its copyright notice. |
| [libwayland](https://gitlab.freedesktop.org/wayland/wayland) (client, egl) | the system's (1.20+) | MIT | Dynamic, system library | Not shipped. |
| [libxkbcommon](https://xkbcommon.org) | the system's | MIT | Dynamic, system library | Keyboard maps for the lab's window. Not shipped. |
| [libglvnd](https://gitlab.freedesktop.org/glvnd/libglvnd) (libEGL, libOpenGL) | the system's | MIT-style (libglvnd's own) | Dynamic, system library | Dispatches to the GPU driver's EGL and OpenGL (Mesa, NVIDIA), which are loaded at run time and never shipped. |

## Data (the app)

Compiled into the app ([docs/design/06](docs/design/06-metadata.md#checking-content-credentials-605)):

| Data | Version | Licence | Use |
|---|---|---|---|
| [C2PA trust list](https://github.com/c2pa-org/conformance-public/tree/main/trust-list), Coalition for Content Provenance and Authenticity, `trust-list/C2PA-TRUST-LIST.pem` | Commit `0b7dcb2b5cfa` (2026-12-21), 38 certificates, SHA-256 pinned in `tools/c2pa/trust-list.py` | **CC BY 4.0** | The certificate authorities whose Content Credentials signers the Metadata pane calls "issuer known". **Attribution: C2PA trust list by the Coalition for Content Provenance and Authenticity, licensed under CC BY 4.0** (https://creativecommons.org/licenses/by/4.0/). The certificates are converted from PEM to DER, not edited (`src/meta/c2pa_trust_list.inc`). |
| [Content Credentials interim trust list](https://github.com/contentauth/verify-site/tree/main/static/trust), Content Authenticity Initiative, `static/trust/anchors.pem` and `allowed.pem` | Commit `a09c33de417c` (frozen list; files last changed 2026-01-08 and 2026-04-21), 27 authorities and 115 signing certificates, SHA-256 pinned in `tools/c2pa/trust-list.py` | **Apache-2.0** | Signers this earlier list knows also read "issuer known". **Credit: the interim trust list from contentauth/verify-site by the Content Authenticity Initiative, licensed under the Apache License 2.0** (https://www.apache.org/licenses/LICENSE-2.0). The certificates are converted from PEM to DER, not edited (`src/meta/c2pa_interim_list.inc`). |

## Data (the Places add-on)

Not linked into the app. The Places add-on ([docs/design/27](docs/design/27-places.md))
ships a place database built by `tools/geo/build_places.py` from:

| Data | Version | Licence | Use |
|---|---|---|---|
| [GeoNames](https://www.geonames.org) `cities1000`, `countryInfo.txt`, `admin1CodesASCII.txt` | Snapshot 2026-10-11 (SHA-256 pinned in the script) | **CC BY 4.0** | Town, region and country names; populations. **Attribution: place names from GeoNames (geonames.org), licensed under CC BY 4.0** (https://creativecommons.org/licenses/by/4.0/). The names are filtered and repacked, not edited. |
| [Natural Earth](https://www.naturalearthdata.com) 1:10m admin-0 countries and admin-1 states/provinces | v5.1.2 (`nvkelso/natural-earth-vector` commit `f1890d9f`) | Public domain | Country and region borders, simplified to ~1 km on coasts and ~250 m on borders. |

## Data (the Driftwire add-on)

Not linked into the app. The Driftwire add-on ([docs/design/28](docs/design/28-driftwire.md),
#472 PR 3), and the `driftwire` command line with it, compile in one word list for its four-word
codes:

| Data | Version | Licence | Use |
|---|---|---|---|
| [BIP 39](https://github.com/bitcoin/bips/blob/master/bip-0039.mediawiki) English word list (`bip-0039/english.txt`), Marek Palatinus, Pavol Rusnak, Aaron Voisine, Sean Bowe | As published in `bitcoin/bips` (2048 words) | **MIT** ("This BIP falls under the MIT License.") | The words of a DHT code; `src/addons/driftwire/wordlist.inc`, generated, unedited, with its notice. |

## The driftwire command line

Not linked into the app. `driftwire`, Driftwire in a terminal
([docs/design/28](docs/design/28-driftwire.md#from-a-terminal-driftwire)), is a program of its own:
packages on Linux, an archive on macOS (the Homebrew tap installs it) and a zip on Windows (the
PowerShell one-liner installs it). It links:

| Component | Version | Licence | Linkage | Notes |
|---|---|---|---|---|
| [FTXUI](https://github.com/ArthurSonzogni/FTXUI) | 7.0.3 | **MIT** | Static (vcpkg; its port builds static libraries only), all three platforms | Lays out and colours what the command line draws: the `dom` and `screen` libraries only, not `component`. Copyright (c) 2019 Arthur Sonzogni. |
| [libsodium](https://libsodium.org) | 1.0.22 | ISC | Static on Linux and macOS; `libsodium.dll` beside `driftwire.exe` on Windows | The engine's cryptography (Noise, ML-KEM-768, CPace, the sealed channel), as in the add-on. Copyright (c) 2013-2026 Frank Denis; the ISC notice ships with every build (below). |
| [BoringSSL](https://boringssl.googlesource.com/boringssl) | 0.20260813.0 | Apache-2.0 | Static on Linux, macOS and Windows | The Tunnel's HTTPS look, as in the add-on; its Apache-2.0 notice ships with every build. |
| [BLAKE3](https://github.com/BLAKE3-team/BLAKE3) | 1.8.7 | **CC0-1.0** (taken under CC0) | Static on Linux and macOS; `blake3.dll` on Windows | Each file's hash, as in the add-on. |
| BIP 39 English word list | (above) | **MIT** | Compiled in (`src/addons/driftwire/wordlist.inc`) | Four-word codes, as in the add-on. |
| GCC's `libstdc++` and `libgcc` | the build's GCC (12 in the packages) | GPL-3.0 with the GCC Runtime Library Exception 3.1 | Static on Linux (`-static-libstdc++ -static-libgcc`) | The exception covers it; nothing to ship. The program then needs only glibc. |
| Microsoft Visual C++ runtime (`vcruntime140.dll`, `vcruntime140_1.dll`, `msvcp140.dll`: those `driftwire.exe` imports) | the build's MSVC toolset redist | Microsoft redistributable terms | Dynamic, Windows: beside `driftwire.exe` in the zip | Copied from Visual Studio's redistributable folder by `tools/package/driftwire-windows.ps1`, Microsoft-signed, as `vcomp140.dll` is for the app: a per-user install takes no administrator, so it cannot run `vc_redist`. The Universal CRT is part of Windows 10 and later. |

The Linux packages carry every notice above in `/usr/share/doc/driftwire/copyright` (DEP-5,
`packaging/linux/copyright`) and the GPL text and NOTICE in `/usr/share/licenses/driftwire/`. The
macOS archive (`driftwire-<version>-macos-universal.tar.gz`: the program, with libsodium, BLAKE3
and FTXUI static and the system's libc++, and its manual page) and the Windows zip
(`driftwire-<version>-windows-x64.zip`: `driftwire.exe`, `libsodium.dll`, `blake3.dll` and the
Visual C++ runtime DLLs above) each carry `LICENSE`, `NOTICE` and the same notices as
`COPYRIGHT.txt`, a copy of `packaging/linux/copyright` (the MIT, ISC and CC0 texts in full; its
opening comment describes the Linux program's linking); CI's artefacts are the same archives.
Catch2 builds only its tests.

## Planned, with the PR that introduces each

Nothing below is linked yet. The table exists so the licence position of a dependency
is settled before it arrives, rather than discovered afterwards.

| Component | Licence | Required linkage | Arrives in |
|---|---|---|---|
| DirectXTex | MIT | Static | Deferred from PR 4 until a thumbnail must be GPU-resident (docs/design/12 2026-09-07) |

### Rules the build enforces

`tools/licence-check.ps1` runs in CI and fails the build on any of these:

1. **FFmpeg configured with `--enable-gpl` or `--enable-nonfree`.** LGPL only. If a filter
   requires GPL FFmpeg, find another way.
2. **A software HEVC or AAC encoder anywhere in the dependency graph** — x264, x265, fdk-aac.
   Decode is what users need; encode is delegated to the GPU or to Media Foundation
   ([docs/design/11](docs/design/11-licensing.md)).
3. **A LibRaw GPL demosaic pack** (`LibRaw-demosaic-pack-GPL2`, `-GPL3`).
4. **FFmpeg, libheif, libde265, LibRaw or Exiv2 linked statically.** LGPL requires that a
   user be able to replace the library with their own build; dynamic linking satisfies
   that trivially, static linking obliges us to ship relinkable object files.

## Source offer

For the LGPL components we ship as DLLs, and for the GPL components, the corresponding
source is offered per release. The About dialog links to it. The exact FFmpeg version and
configure line are published alongside each release — this is a release obligation, not a
formality, and PR 8 is where the release pipeline that produces it lands.

### How it tracks the running build (PR 8)

docs/design/13 is explicit that the offer must track the **running build**, not a frozen v1.0
snapshot: "have the About dialog link to the offer for *the running build*".

- About reads the version from the host exe's `VERSIONINFO`, which CMake fills from
  `project(VERSION)` — there is no second version number anywhere — and links to
  `releases/tag/v{version}`. A build three versions old links to its own tag, not to
  whatever happens to be newest.
- `tools/package/build-release.ps1` cuts every release, so every release has a tag, and
  the per-release source archive belongs on that tag.

**Still a human step.** Attaching the corresponding source per release — the exact FFmpeg,
libheif, libde265 and LibRaw sources with the configure lines from the pinned vcpkg
baseline in `vcpkg.json` — is not automated yet. Until it is, a published release whose tag
carries no source archive is out of compliance, and About links to a tag that does not
answer the offer. This is exactly the obligation docs/design/13 warns "quietly rots"; it belongs
in the same pipeline step that signs.
