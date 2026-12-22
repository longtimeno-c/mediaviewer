# Licensing & Patents

MediaViewer's own licence, how each third-party library is licensed and linked, the codec-patent
position, and the build checks that enforce it. The per-library list with versions is
[THIRD-PARTY.md](../../THIRD-PARTY.md).

## The app's licence

MediaViewer is **GPL-3.0-or-later**. `LICENSE` is the GPL-3.0 text, `NOTICE` carries the
copyright line, and every first-party source file carries
`// Copyright (C) 2026 longtimeno-c` and an SPDX identifier. `vcpkg.json` declares the same
licence.

Because the app is GPL, Exiv2 (GPL-2.0-or-later upstream) is used under the GPL, and FFmpeg,
libheif, libde265 and LibRaw are compliant without a commercial licence. GPL-3.0 (rather than
2.0) lets the in-app About serve as the GPLv3 "Appropriate Legal Notices" and makes the
statically linked Apache-2.0 Crashpad client compatible outright.

Distribution is direct download only; there is no Microsoft Store channel.

**Attribution.** The project requires only what the GPL allows: keep copyright notices, ship
`LICENSE` and `NOTICE`, mark modified files, show the Appropriate Legal Notices in the UI. No
further terms (GPL §10); the name and icon are a trademark request in the README, not a licence
clause.

## FFmpeg

FFmpeg is the video pipeline ([video](05-video-pipeline.md)), built **LGPL-2.1+ only**: no
`--enable-gpl`, no `--enable-nonfree`. The pinned vcpkg port configures `--enable-d3d11va
--enable-dxva2 --enable-shared` with `--disable-libx264 --disable-libx265 --disable-libfdk-aac`.

- **Dynamically linked**: `avcodec`, `avformat`, `avfilter`, `avutil`, `swresample`, `swscale`
  ship as DLLs (dylibs in `MediaViewer.app/Contents/Frameworks`), so a user can substitute their
  own build as the LGPL requires.
- Enabled features: `avcodec avformat avfilter swresample swscale dav1d nvcodec qsv amf webp`.
  `nvcodec` / `amf` are header-only (the GPU driver is loaded at run time); `qsv` links oneVPL.
- **Encoding uses hardware encoders only**: NVENC (`h264_nvenc` / `hevc_nvenc`), Quick Sync
  (`h264_qsv`), AMF, the Media Foundation H.264 encoder, and VideoToolbox on macOS
  ([video editing](08-video-editing.md)). libwebp provides clip → WebP. The GPL licence of the
  app does not relax this: the objection to x264/x265 is patent exposure, not copyleft.

## Codec patents

| Codec | Decode | Encode |
|---|---|---|
| H.264 / AVC | Bundled (FFmpeg) | OS / GPU encoder only |
| **HEVC / H.265** | Bundled (FFmpeg, libde265); the OS / GPU decoder is preferred when hardware-backed | **No software encoder.** OS / GPU encoder only |
| AV1 / VP9 | Royalty-free; dav1d is the AV1 software fallback | — |
| JPEG, PNG, WebP | Free | libwebp (clip → WebP) |
| AAC | FFmpeg decoder | No software encoder (no fdk-aac) |

Position: bundle decoders, never bundle a software HEVC or AAC encoder.

## Library licences and linkage

| Library | Licence | Linkage |
|---|---|---|
| libjpeg-turbo | IJG / BSD-3 | DLL (Windows), static (macOS) |
| libspng, zlib | BSD-2, Zlib | DLL / static |
| giflib | MIT | DLL / static |
| libwebp, libsharpyuv | BSD-3 | DLL / static |
| libavif, dav1d, libyuv | BSD-2 / BSD-3 | DLL / static |
| libtiff, liblzma | libtiff (BSD-like), 0BSD | DLL / static |
| FreeType, HarfBuzz | FTL (of the FTL / GPL-2.0+ dual licence; combines with GPL-3.0), MIT | DLL / static. DOCX text; no optional features |
| **libheif** | **LGPL-3** | **Always dynamic.** vcpkg default features off: the port's `hevc` feature is the x265 encoder |
| **libde265** | **LGPL-3** | **Always dynamic.** HEVC decode for libheif; a hard dependency, not a feature, so HEIC decode does not pull x265 |
| **LibRaw** | **LGPL-2.1** (of the LGPL / CDDL dual licence) | **Always dynamic.** No `LibRaw-demosaic-pack-GPL2/3` |
| **Exiv2** (+ Brotli, Expat) | **GPL-2.0-or-later** (MIT for the transitive pair) | **Always dynamic** |
| Little CMS (lcms2) | MIT | DLL / static |
| SQLite | Public domain | DLL / static |
| Crashpad (+ mini_chromium) | Apache-2.0 (BSD-3) | Client static; `crashpad_handler` a separate program |
| BLAKE3 | CC0-1.0 (dual CC0 / Apache-2.0, taken under CC0) | DLL / static; static in the Linux `driftwire` |
| libsodium | ISC | DLL / static; static in the Linux `driftwire` |
| Wintun (Windows) | Source GPL-2.0; the signed prebuilt `wintun.dll` under WireGuard LLC's "Prebuilt Binaries License"; `wintun.h` GPL-2.0 OR MIT | **Not shipped yet; allowed by the owner's call (2026-11-19, [12](12-decision-log.md)).** The official signed DLL, unchanged and under its own name, ships beside the VPN's service program, which loads it at run time with the API declared from `wintun.h` under MIT. Its licence permits shipping it beside software that uses only `wintun.h`, but is not GPL-compatible, so the copyright holder grants a GPL-3.0 §7 permission for it (`LICENSE-WINTUN.md`). That permission covers only longtimeno-c's code, so `wintun.dll` is never to be loaded into `MediaViewer.exe`, where Exiv2 (GPL-2.0-or-later, other authors) runs; only the service, which holds no third-party GPL code, loads it. Until the service ships, no release carries `wintun.dll`, so the add-on says the VPN is not available on Windows (a build with the DLL beside it runs it in process when elevated, the stopgap). WireGuard LLC's licence text ships with the DLL |
| BoringSSL | Apache-2.0 | Static everywhere (the x64-windows overlay triplet makes this one port static); the Driftwire engine and `mv-driftwire-relay` only, never the app or the core: the Tunnel's TLS with a browser's ClientHello (2026-11-12, [spike](../plans/driftwire-tls-spike.md)). It cannot share an install with OpenSSL; nothing pulls OpenSSL. Built by vcpkg with Perl, NASM and Go as build tools; its `bssl` tool is not shipped |
| FTXUI | MIT | Static (its vcpkg port is static only); the `driftwire` command line's look, its `dom` and `screen` parts. Never in the app or an add-on |
| Lua 5.4.8 | MIT | **Static, vendored** in `third_party/lua` (both platforms): the add-on script runtime ([25 §9](25-open-addons.md#9-code-how-a-strangers-add-on-runs)). Interpreter only; no JIT exists in Lua, and `io` / `os` / `package` / `debug` are not compiled in. `tools/licence-check.ps1` fails if one of those files, or a `luajit` / `luasocket`-style port, appears |
| Dear ImGui | MIT | Static; present lab and F3 overlay only |
| LAION CLIP-based-NSFW-Detector heads (weights, d6bb8fe) | MIT, (c) 2022 Christoph Schuhmann | Converted at pack build (`tools/package/sensitive-export.py`) into each picture tower's `sensitive.bin` (#833). Only the heads: LAION's metadata parquets are never fetched |
| OpenVINO Open Model Zoo open-closed-eye-0001 (weights) | Apache-2.0 | Compiled in (`src/edit/eye_state_weights.inc`, from `tools/eyes/export_eye_state.py`): the Faces tool's *Eyes closed* |
| Catch2 | BSL-1.0 | Tests only |
| Velopack, BouncyCastle.Cryptography | MIT | Managed assemblies (Windows updater) |
| Sparkle | MIT | Framework in `Contents/Frameworks` (macOS updater) |
| .NET 8, Windows App SDK / WinUI 3 | MIT | Shipped self-contained with the Windows chrome |
| Microsoft OpenMP (`vcomp140.dll`), LLVM OpenMP | MS redistributable; Apache-2.0 WITH LLVM-exception | Dynamic, beside LibRaw |
| Microsoft Visual C++ runtime (`vcruntime140*.dll`, `msvcp140.dll`) | MS redistributable | Dynamic, beside `driftwire.exe` in the command line's Windows zip only |
| Cozette font | MIT | Bundled TTF |
| Final Cut Pro's `ProExtension.framework` | Apple, proprietary | **Not shipped.** The Mac FCP extension ([NLE search](23-nle-search.md)) `dlopen`s the copy inside the user's installed Final Cut Pro at run time, because FCP's extension point requires its classes. The copyright holder accepts loading it into the GPL extension |

Everything in the table is attributed in [THIRD-PARTY.md](../../THIRD-PARTY.md), which is
shown in the About dialog and copied into `MediaViewer.app/Contents/Resources` with `LICENSE`.
On macOS `tools/mac/macpack.py` fails the bundle if any dylib reference points outside it.

## Data

The Places add-on ([27-places.md](27-places.md)) ships a place database built from data, not
linked code:

| Data | Licence | Obligation |
|---|---|---|
| GeoNames `cities1000`, `countryInfo`, `admin1CodesASCII` (place and region names, populations) | **CC-BY 4.0** | Attribution wherever the names are shown: a line in the About box on both hosts, [THIRD-PARTY.md](../../THIRD-PARTY.md), the add-on's notice, and the blob's own `META` |
| Natural Earth 1:10m admin-0 / admin-1 (borders) | Public domain | None; credited anyway |

The app itself compiles in two C2PA trust lists (#605, `src/meta/c2pa_trust_list.inc` and
`c2pa_interim_list.inc`), the certificates whose Content Credentials signers it calls "issuer
known":

| Data | Licence | Obligation |
|---|---|---|
| C2PA trust list (`c2pa-org/conformance-public`, `trust-list/C2PA-TRUST-LIST.pem`), certificates unedited, PEM to DER | **CC BY 4.0** | Attribution in [THIRD-PARTY.md](../../THIRD-PARTY.md), which About shows, and in the generated file's header |
| Content Credentials interim trust list (`contentauth/verify-site`, `static/trust/anchors.pem` and `allowed.pem`), certificates unedited, PEM to DER | **Apache-2.0** | Credit in THIRD-PARTY.md and the generated file's header, as for the eye-state weights. No NOTICE file upstream. Compatible with GPL-3.0 |

The Driftwire add-on (#472 PR 3) compiles in the BIP 39 English word list (**MIT**, its notice
kept in `src/addons/driftwire/wordlist.inc` and [THIRD-PARTY.md](../../THIRD-PARTY.md)) for its
four-word codes. It adds no library: the DHT client, SHA-1, bencoding and the UDP transport are
the add-on's own code, and Argon2id, Ed25519, ristretto255 (CPace) and ML-KEM-768 are libsodium's.

The `driftwire` command line ([28](28-driftwire.md#from-a-terminal-driftwire)) is a program of its
own under the same GPL-3.0-or-later, and compiles in the same word list. On Linux it is one binary
with libsodium, BLAKE3, FTXUI and GCC's C++ runtime linked in: libsodium's ISC notice and FTXUI's
and the word list's MIT notices go with every copy, so each package carries them in a DEP-5
`/usr/share/doc/driftwire/copyright` (`packaging/linux/copyright`) beside the GPL text and NOTICE;
`libstdc++` / `libgcc` are static under the GCC Runtime Library Exception, which asks for nothing.
The corresponding source of that binary includes the pinned libsodium, BLAKE3 and FTXUI sources
(the copyright file names each archive); the release page's source offer covers them as it covers
the app's (below). The macOS archive carries the program (libsodium, BLAKE3 and FTXUI static, the
system's libc++), its manual page, the GPL text, NOTICE and the same notices as `COPYRIGHT.txt`;
the Windows zip carries `driftwire.exe`, `libsodium.dll` and `blake3.dll` (x64-windows is a dynamic
triplet; FTXUI is static), the Visual C++ runtime DLLs it imports (Microsoft's redistributable
files, beside the program as `vcomp140.dll` is beside LibRaw, since a per-user install cannot run
`vc_redist`), the GPL text, NOTICE and `COPYRIGHT.txt`. `tools/package/driftwire-windows.ps1`
fails the zip if the program needs any other DLL that Windows does not have.

CC-BY 4.0 data in a GPL program is fine. The licences cover different works: the data is not a
derivative of the code, and the attribution is a notice, not an added restriction on the program
(GPL §7(b) allows "preservation of specified reasonable legal notices or author
attributions"). `tools/package/addon-pack.py` allows code licences only. The Places package needs
`CC-BY-4.0` and a public-domain marker added to its allowed set when the add-on is packed.

## The Local search pack's own libraries

The AI pack ([17](17-local-ai-search.md#the-ai-pack-delivery)) carries code the app does not:
ONNX Runtime (MIT, with Microsoft's ThirdPartyNotices) and, from #354, **PDFium** for a PDF's
text: bblanchon/pdfium-binaries chromium/8066, pinned by SHA-256 in `cmake/ai.cmake`, loaded at
run time from the pack's folder. PDFium is BSD-3-Clause; the binary also carries FreeType (FTL),
libjpeg-turbo (IJG / BSD-3 / Zlib), ICU (Unicode-3.0), libpng (libpng-2.0), OpenJPEG (BSD-2),
Little CMS and simdutf (MIT), abseil and LLVM libc (Apache-2.0), zlib, and Anti-Grain Geometry
2.3 (a notice-only permission, `LicenseRef-AGG-2.3`). All permissive and GPL-3.0-compatible. The
pack's manifest labels the library with their conjunction, `addon-pack.py` allows those
identifiers, and the upstream notices ship as `LICENSES/pdfium` in the pack. Nothing of PDFium
is in the base install tree.

## Model weights fetched on request

An add-on's model weights are not in its zip or the install tree: the signed manifest pins them
under `remote` and the add-on downloads them when the user clicks Download
([29](29-enhance.md)). `addon-pack.py` accepts a pin under the allowed set above, plus
**CreativeML OpenRAIL-M** for remote weights only (owner, 2026-11-03), for Enhance's Restyle
(InstructPix2Pix). OpenRAIL-M is not an open-source licence: it adds use restrictions, which are
passed on to the user with the model's credit in Settings → Add-ons → Enhance. Nothing under it
is linked into or shipped with the program.

## Source offer

About reads the version from the host exe's `VERSIONINFO` (filled from CMake's
`project(VERSION)`) and links to `releases/tag/v{version}`, so the offer tracks the running
build. Release notes carry the source commit. Attaching the corresponding source archives for
FFmpeg, libheif, libde265 and LibRaw with their configure lines to each tag is a manual release
step, not yet automated ([RELEASING.md](../../RELEASING.md)).

## Enforcement

`tools/licence-check.ps1` runs in CI on every push and pull request (and in `build-release.ps1`).
The `policy` job checks the manifests; the binary checks (2 and 3) need an install tree, so CI's
Windows dependencies job runs it over `build/vcpkg_installed` on every pull request, and both
release jobs run it before packaging: Windows over `build/vcpkg_installed`, macOS over
`build/vcpkg_installed` and `build/vcpkg_dynamic` (the LGPL dylibs the app bundles). Each install
tree is judged on its own, and a tree that was named but is missing fails. It fails on:

1. A forbidden port in either manifest (`vcpkg.json`, `tools/mac/dependencies/vcpkg.json`):
   `x264`, `x265`, `fdk-aac`, `libbluray`, a `libraw-demosaic-pack*`, or an FFmpeg `gpl` /
   `nonfree` feature.
2. FFmpeg's configure string, read from the built avutil/avcodec/avformat DLLs or dylibs, containing
   `--enable-gpl` or `--enable-nonfree`, or enabling a forbidden encoder.
3. FFmpeg, libheif, libde265, LibRaw or Exiv2 present as a static library (`.lib` / `.a`) with
   no DLL or dylib beside it, or a forbidden encoder library (x264, x265, fdk-aac) installed.
4. `LICENSE` missing or not GPL-3.0, `NOTICE` missing, `vcpkg.json` not declaring
   GPL-3.0-or-later, or `THIRD-PARTY.md` missing.
