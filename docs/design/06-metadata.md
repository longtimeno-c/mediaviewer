# 06 — Metadata

How metadata is read into one model, shown (pane, overlays, sort), and written safely
(single-file edits, XMP sidecars, revert).

## Libraries

- **Exiv2** (`exiv2[bmff,png,xmp]`) — EXIF, IPTC, XMP and maker notes, read and write, for
  JPEG, TIFF, PNG, WebP, HEIF/AVIF and RAW. Statically from vcpkg on Windows; dynamically from
  `tools/mac/dependencies` on macOS.
- **FFmpeg (libavformat)** — container and per-stream facts for clips, read in-process
  ([`src/meta/clip.cpp`](../../src/meta/clip.cpp)).

The code is in [`src/meta/`](../../src/meta/), shared by both hosts.

## Unified property model

One vocabulary for the UI ([`src/meta/meta.h`](../../src/meta/meta.h)). `meta::read(path)`
fills a `metadata`:

```cpp
enum class origin { exif, iptc, xmp, container, computed,   // Exiv2, libavformat, the viewer
                    c2pa, png_text, icc, xmp_raw };         // #290: meta/parse.h

struct geo_point { double lat = 0, lon = 0; std::optional<double> altitude; };
// summary also holds: std::optional<geo_point> where; std::string made_with; bool ai_generated;

struct property {          // one row of the full tree
  origin      space;
  std::string group;       // "Exif.Photo", "Xmp.dc", "Container", "Video #0"
  std::string name;        // "ExposureTime"
  std::string label;       // "Exposure Time"
  std::string value;       // human form "1/250 s"
  std::string raw;         // untranslated "1/250"
  std::string raw_tag;     // full key — the origin is never lost
};

struct metadata {
  summary                  s;           // the card
  std::vector<property>    properties;  // the full tree
  std::vector<stream_info> streams;     // per stream: kind, codec, label/value fields
  std::vector<chapter>     chapters;
  std::vector<af_point>    af_points;   // stored grid, 0..1
  // + orientation, rating, comment, display_orientation, write target …
};
```

Reading is worker-thread work and happens once per opened item. Missing metadata is not an
error: an empty field set comes back OK; an error means the file could not be read. A sidecar
beside a file wins on read for rating and comment.

Views:

1. **Summary** (`summary_rows`) — dimensions, file size, format, camera, lens, exposure,
   aperture, ISO, focal length, date taken, GPS, duration, codec, bitrate. Every row for the
   item's kind is present; an empty one shows "—" so missing reads as missing. The one
   exception is **Made with** (#290), shown only when the file names a generator or says it
   is AI-made ("ChatGPT · AI-generated"): no provenance is not a gap a file is expected to fill.

   **The date row** (#415, `summary_date`) is one row whose label says which date it is.
   **Date taken** is the capture stamp (EXIF `DateTimeOriginal`, `DateTimeDigitized`,
   `DateTime`, then XMP `exif:DateTimeOriginal`, `photoshop:DateCreated`, `xmp:CreateDate`;
   the XMP sidecar's wins, as its rating does) and always wins. A clip's is QuickTime's
   `com.apple.quicktime.creationdate` (the camera's wall clock with its zone), then the
   container's `creation_time`, then `date`: an iPhone writes `creation_time` in UTC, which read
   as a wall clock is hours out abroad or in summer and a day out near midnight. Without one, the row falls back
   to **Created** (the active C2PA manifest's `c2pa.created` action `when`, shown in UTC like
   Signed at, and listed in All tags beside it), else **Signed at** (`C2PA.signature.time`),
   else **File created** (Windows creation time / macOS birth time, local, taken from the
   `io::stat_path` that already reads the size: no extra syscall, and never per folder row).
   None of the fallbacks is a capture time: `date_taken_key` (sort, search, #404) stays the
   capture stamp, nothing writes a fallback back, and Edit on a fallback row opens an empty
   Date taken field (both hosts match the four labels). The on-canvas date line uses the same
   text.
2. **Full tree** ("All tags") — every tag, grouped by source, searchable, raw key and value
   kept. A row's value is Exiv2's print, except XMP `Iptc4xmpExt:DigitalSourceType` (#402):
   Exiv2's vocabulary knows five IPTC terms and prints any other (`trainedAlgorithmicMedia`)
   as "(value)", so the row shows the reading and the whole value, "AI-generated
   (http://cv.iptc.org/newscodes/digitalsourcetype/trainedAlgorithmicMedia)". Both hosts list every row (Windows uses a virtualised `ItemsRepeater`; there is no row
   cap in the pane). The read model caps a file at 4 000 rows so a hostile file cannot build a
   100 MB tree.
3. **Streams** — per video/audio/subtitle/data/attachment stream: codec and labelled fields
   (profile/level, resolution, pixel format, bit depth, frame rate, colour, HDR mastering
   metadata, rotation, channels, sample rate, language…), plus chapters.

Below all three, at the very bottom of the pane whichever tab is open, an installed add-on may
add a section for the file on screen (Places: the place, the coordinates and a map that zooms
under the cursor; owner, 2026-10-12; how it is drawn: [27](27-places.md#the-map)). It is asked for only while the pane shows, never for a file without coordinates when
it needs them, and runs on the add-on's worker; without the add-on the pane is as above
([25](25-open-addons.md#implementation-notes-prs-58-59-2026-10-11)). A file's coordinates alone
come from a bounded read, `meta::read_location` (`src/meta/location.h`), for a search provider
walking a folder.

`summary` also carries numeric clip facts (audio channels, sample rate, every codec) for
non-human consumers such as the Spotlight importer, and the date-taken sort key.

**Position as numbers** (#290): `summary::where` keeps the GPS fix the `gps` display string is
made from — WGS 84 degrees, north and east positive, altitude in metres (negative below sea
level) when the file gives one. Sources in order: EXIF `GPSLatitude/Longitude` (+Ref,
`GPSAltitude`/`GPSAltitudeRef`); else XMP `exif:GPSLatitude/GPSLongitude` in XMP's
`"DDD,MM.mmmk"` / `"DDD,MM,SSk"` form (drones such as DJI write only these) with
`exif:GPSAltitude`; else a clip's ISO 6709 `com.apple.quicktime.location.ISO6709` /
`location`, altitude included; else (#606) the first fix of a clip's telemetry route (below).
Place names and the map (#344) read `where`, never the string.

## Telemetry routes (#606)

GoPro cameras and DJI drones write no ISO 6709 tag: the position is in a telemetry stream,
many fixes a second. [`src/meta/telemetry.h`](../../src/meta/telemetry.h) reads it, in
`mv_meta_parse` with the other portable readers (bytes or text in, points out, capped, fuzzed by
`fuzz_meta_gpmf`); `clip.cpp` hands it packets through libavformat.

| Source | Track | What is read |
|---|---|---|
| GoPro (HERO5 on) | the "GoPro MET" data track, codec tag `gpmd`, one GPMF payload a second | KLVs (FourCC, type, struct size, big-endian repeat, 4-byte padding), `DEVC` > `STRM`; `GPS5` (lat, lon, alt, 2D and 3D speed as int32 over `SCAL`) with the stream's `GPSF` fix and `GPSP` precision; `GPS9` (HERO11 on, its `TYPE` "lllllllSS") with fix and DOP per sample |
| DJI | the text subtitle track drones write beside the picture (the same text as their `.SRT`) | `[latitude: …] [longitude: …]` (or DJI's `longtitude`, a space before the colon), `abs_alt` / `altitude`; older models' `GPS(lon, lat, alt)`, longitude first |

- **Which fixes count:** a 2D or 3D fix (`GPSF` ≥ 2; a stream with no `GPSF` is taken at its
  word) with a dilution of precision of 5 or better (`GPSP` ≤ 500, `GPS9`'s DOP ≤ 5); never
  exactly 0, 0 (what a receiver without lock reports, and what DJI writes every frame before it
  has one); never off the globe. A `STRM` with no `SCAL` cannot be read and is skipped.
- **The route** (`route_builder`): fixes in order, a point within 1 m of the last one kept is
  dropped (a camera on a tripod writes the same fix 18 times a second), and past 20 000 points
  every other point goes and the step doubles, so a long drive keeps its shape at a coarser
  spacing. `metadata::route` holds it; the pane's All tags gain a `Telemetry` group (source,
  fixes, route points).
- **How much is read.** The **tag pass** (`read_search_facts`, `read_location`, the folder walk's
  meta_cache.db) reads the telemetry's head only: packets of that one track (every other stream
  discarded), until the first fix, at most 8 `gpmd` packets or 60 DJI cues. It keeps the first fix
  as `where` and `search_facts::has_route` (meta_cache.db's `has_where` bit 2; facts version 4,
  so each cached row is read once more). The **pane's read** (`meta::read`, when the pane or the
  info overlay wants the record) takes every packet, up to 250 000. `meta::read_route(path, n)`
  (`location.h`) is the header and the whole telemetry, thinned to `n` points evenly spaced, the
  first and last kept; a still is refused from its first kilobyte without an FFmpeg open. It
  serves the add-on host table's `route_of` ([27](27-places.md) "Routes").
- **Which text tracks are DJI's.** Only an MP4 / MOV's text tracks are candidates (DJI writes
  those; Matroska's and AVI's demuxers read through every cluster of a discarded stream, so a
  film's subtitles there would walk the file). A candidate whose first 10 cues have neither a fix
  nor DJI's shape (`dji_text_shape`: the latitude / longitude keys or a `GPS(` group, whatever the
  values, so a drone's cues before lock still count) stops being read, and the read stops when no
  candidate is left: a film's subtitles cost ten cues.
- **Who else does the full read.** `meta::read` serves Import's capture record and the Mac's
  Spotlight importer as well as the pane, so those read a GoPro or DJI clip's whole telemetry too
  (one small `gpmd` packet a second, on their workers).
- **A late lock.** The tag pass stops after 8 `gpmd` packets (about 8 s): a GoPro clip whose GPS
  locks later has no `where` in meta_cache.db, so Places, `location_of` and folder `place:` miss it,
  and the AI pack does not ask for its track. Its pane still shows the position and the route.
- An ISO 6709 tag, when a clip has one, stays its position; the route is kept beside it.
- **Not read:** DJI's newer `djmd` protobuf track (Mini 4 Pro, Avata 2, Osmo Action 4 and later)
  has no published schema, and no sample was at hand to build it from; those clips get no route
  until it is. Nor are speed, the IMU streams or the GPS time used.

## Beyond Exiv2 (#290)

Exiv2 does not surface everything a file carries. [`src/meta/parse.h`](../../src/meta/parse.h)
holds portable, bounds-checked readers (library `mv_meta_parse`: no Exiv2, no FFmpeg, no platform
header, D9) whose rows join the tree:

| Origin / group | What | From |
|---|---|---|
| `c2pa` "Content Credentials (C2PA)" | Claim generator (`claim_generator_info` name + version, else `claim_generator`), title, actions, digital source type, software agent, signer (leaf certificate subject O / CN), certificate issuer, signing time (RFC 3161 `genTime`), manifest and ingredient counts, and "Validation: not checked" | The JUMBF store: JPEG APP11 (segments reassembled by sequence number, continuation headers dropped, the instance labelled `c2pa` chosen), PNG `caBX`, ISO-BMFF top-level `uuid` (C2PA UUID, purpose `manifest`) or `c2pa` box in HEIF / AVIF / MP4 / MOV |
| `c2pa` "C2PA assertions" | Every assertion of every manifest (active first) and the claim, flattened to `label.path[n].key = value`; byte strings shown as their size | CBOR (bounded decoder) and JSON boxes |
| `png_text` "PNG text" | Every `tEXt`, `zTXt` and `iTXt` chunk, compressed or not, keyed `PNG.<chunk>.<keyword>`, `iTXt` language in the label; text shown up to 2 048 characters | Latin-1 by the spec, UTF-8 kept when valid; XMP and Exiv2's "Raw profile type" chunks stay Exiv2's |
| `icc` "ICC profile" | Description, copyright, device manufacturer / model, version, class, colour space, PCS, date, CMM, creator, rendering intent | The profile Exiv2 already reassembled (`desc` / `text` / `mluc`). The description also replaces the summary's "Embedded ICC profile" placeholder |
| `xmp_raw` "Xmp.<prefix>" | Any leaf of the XMP packet Exiv2 did not list, keyed as the packet spells it in Exiv2's path form (`History[2]/stEvt:action`) | An RDF walk over the packet Exiv2 holds (`codec/xml.h`, DOCTYPE refused); checked against Exiv2's keys by namespace URI. Exiv2 0.28 registers unknown namespaces itself, so in practice this is a safety net for what it cannot key |
| `container` "JFIF", "JPEG", "WebP", "HEIF", "PNG" | JFIF version / density / thumbnail, JFXX, COM comments, Adobe APP14 transform; WebP features, canvas, loop count, background, frames, lossy / lossless, alpha; HEIF brands, primary item, item types, references, `mime` items, auxiliary images (alpha, depth, HDR gain map), `nclx` colour, bits per channel; PNG `pHYs`, `sRGB`, `gAMA`, `acTL` | The container's own structures |

Cost: the readers run over the 8 MB prefix `read` already holds, and the packet and profile
Exiv2 already parsed; only ISO-BMFF opens the file again, for a top-level header walk and the
boxes it keeps (meta ≤ 4 MB, C2PA ≤ 32 MB). Every loop, nesting level, decompression (1 MB per
chunk, 8 MB per file), string and row count is capped. Nothing is validated and nothing goes
online (rule 6): a C2PA signature, hash or certificate chain is shown as the file states it.
`read_date_taken` does not run them. Each reader has a libFuzzer harness (`fuzz_meta_*`,
[09-build-and-test.md](09-build-and-test.md)).

All of these rows are **read-only** (`row_access`, rule 5): only Exiv2's own EXIF / IPTC / XMP
rows go through `access_of`, and PR 12's writer and sidecar rule are unchanged.

## Made with and AI provenance (#290)

`summary::made_with` and `summary::ai_generated` are derived once, in the core, by
`derive_provenance` ([`src/meta/generators.h`](../../src/meta/generators.h)) from what the
readers collected. One table of known generators (ChatGPT / GPT-4o / gpt-image, DALL·E, Sora,
OpenAI, Adobe Firefly, Midjourney, Stable Diffusion and its UIs — AUTOMATIC1111, ComfyUI,
InvokeAI, Fooocus, NovelAI, DreamStudio — Bing Image Creator, Microsoft Designer, Meta AI,
Google Imagen / Gemini, Leonardo.Ai, Ideogram, FLUX, Runway, Luma, Kling, Krea, Playground,
Canva Magic Media, Recraft, NightCafe, Craiyon, Grok), matched as whole words, ignoring case,
the more specific spelling first; tested in `mv_tests "[provenance]"`.

- **made_with** is the first table match in: C2PA claim generator, C2PA action software agents,
  PNG `Software`, other PNG generator text (`Generator`, `Source`, `Model`, the `Version:` tail
  of `parameters`), XMP `CreatorTool`, EXIF `Software` (or a clip's software tag). Else
  "Stable Diffusion" for a PNG `parameters` chunk, or "ComfyUI" for `prompt` / `workflow` JSON
  chunks. Else the C2PA claim generator as written — a signed claim names its tool even when
  it is not a generator ("Adobe Photoshop 25.0"). A camera's or an editor's Software that the
  table does not know is **not** "made with".
- **ai_generated** is true on positive evidence only: a C2PA action's or XMP
  `Iptc4xmpExt:DigitalSourceType` of `trainedAlgorithmicMedia` or
  `compositeWithTrainedAlgorithmicMedia` (IPTC URI or bare term, in any manifest of the store,
  since an ingredient's AI origin is still evidence), a table match, or the PNG generator chunks.
- Never from the file name, never from pixels. A file with no provenance is not "not AI":
  missing metadata proves nothing, and nothing in the UI says otherwise.

The hosts get these as POD next to the tables: `chrome_meta_args` (Windows, 96 bytes) and
`mv_chrome_meta_facts_get` / `mv_chrome_meta_made_with` (Mac bridge); see
[14-abi.md](14-abi.md). The summary's header, the described file's name with its extension
(owner, 2026-12-22), rides along the same way: `chrome_meta_args::file_name` on Windows,
`mv_chrome_meta_file_name` on the Mac, both from `shell::pane_file_name`: the listing's name (a
server's name for a remote item, never a cache file), nothing for an unsaved clipboard image. It is
cut in the middle when long, the whole name on hover, and is shown on screen only, never logged.

`summary::ai_evidence` (#345) is the deciding fact as one line for a person, most authoritative
first: an AI source type ("Content Credentials (C2PA): AI-generated (trainedAlgorithmicMedia)",
or "Includes AI-generated elements (compositeWithTrainedAlgorithmicMedia)" for a composite; the
XMP term reads "IPTC digital source type (XMP): …"), else the field whose generator matched
("XMP CreatorTool: Midjourney", value capped at 80 bytes), else the PNG generator chunks. It is
empty whenever `ai_generated` is false.

## The AI badge (#345)

When the item on screen says it was AI-made, a small badge — the letters "AI" in the theme's face, 44 × 20 pt, no sparkle (2026-11-05, [20 "Craft rules"](20-edit-workspace.md#craft-rules)) — sits
in the bottom-right of the canvas: 16 pt in from the right (or from a right-hand pane), 10 pt above
the filmstrip or the bottom edge, and above a clip's transport bar. Hover or keyboard focus shows
"Made with <generator>" (or "AI-generated" when nothing names the tool) and the evidence line.
**Positive evidence only: a file that says nothing gets no badge, and there is never a "not AI"
mark.** The text is decided once in `shell/ai_badge.h`, shared by both hosts.

- **Chrome, not canvas.** SwiftUI (`AIBadgeView.swift`, an `NSHostingView` over the
  `CAMetalLayer`) and WinUI (`IslandHost.AiBadge.cs`, its own island, like the transport) draw
  it. Showing, hiding or hovering it never touches the input snapshot, so a still with the badge
  up idles at 0 presents. Switching the setting skips the snapshot poke the other view settings
  make. Hidden under the gallery, Settings and the Video Editor (and, on Windows, with fullscreen
  chrome hidden).
- **Where the answer comes from, pane closed.** The full read is 7–40 ms of Exiv2 or libavformat per file and
  only runs when something shows metadata. The badge asks `meta_store::provenance` instead: a full
  record already held answers it; otherwise `meta::probe_provenance`
  ([`src/meta/probe.h`](../../src/meta/probe.h)) runs once on the pool, after the same 90 ms
  pause as a metadata read, so held arrows probe nothing and nothing sits ahead of the picture.
  The probe reads only where provenance lives, by seeking, and feeds the same readers and
  `derive_provenance`:

  | File | What the probe reads |
  |---|---|
  | JPEG | APP11 (C2PA), the first APP1 XMP and APP1 EXIF IFD0 `Software`; other segments stepped over unread |
  | PNG | `caBX`, text chunks (the first XMP `iTXt` included), `eXIf`; image data skipped by seeking |
  | WebP | the first `EXIF` and `XMP ` chunks |
  | TIFF and TIFF-based RAW | IFD0 `Software` and XMP (tag 700): TIFF, DNG, CR2, NEF, ARW, PEF, ORF (`IIRO` / `IIRS` / `MMOR`), RW2 (`IIU\0`) |
  | RAF | the embedded JPEG's header segments, through the offset and length at bytes 84 / 88 |
  | CR3 | `moov`'s Canon box (`CMT1` is an IFD0) and the top-level XMP `uuid` |
  | HEIF, AVIF | the top-level C2PA box; the `meta` box's first `Exif` item and first `application/rdf+xml` mime item, through `iinf` / `iloc` (file offsets or `idat`) |
  | MP4, MOV | the top-level C2PA box and XMP `uuid`; `moov` found wherever it sits, its children's headers walked to `udta` / `meta` alone: `©swr`, `©too` (QuickTime strings or iTunes `data`), the `com.apple.quicktime.software` key, `udta/XMP_` |

  Each extent is capped (1 MB XMP, 256 KB EXIF, 1 MB for a HEIF `meta`, a clip's `udta` / `meta`
  or CR3's Canon box); the first instance of each kind is kept, as the full read keeps; every byte
  read from the file counts against one budget (a largest C2PA box plus 1 MB). A file that would
  need more is "unknown": no badge, never a longer read. An XMP sidecar is not read: sidecars are
  the full read's, and MediaViewer writes only ratings and edits there. The full read merges the
  probe's evidence for the fields its own readers miss (a clip's XMP; PNG text or a C2PA store
  past its 8 MB prefix — C2PA only when the prefix held no store, so a store is never parsed
  twice), so the pane and the badge always agree. A store only the probe reached also gives
  All tags its `c2pa` rows (#402): the probe's reader hands them back from the one parse, so a
  store past the prefix lists exactly the rows the same store in the head would; tests hold the two to each other fixture by fixture (`[probe]`), and
  `fuzz_meta_probe` fuzzes the whole walk. Cost (`mv_tests "[.perf-meta]"`, warm, median): 38 µs
  for a 6 MP camera JPEG against 15 ms for the full read, 49 µs for a 60 s 1080p MOV (moov at the
  end) against 12 ms, 32–93 µs for DNG / NEF / ARW, 307 µs for a CR3, 54 µs for a HEIC. Answers are
  kept in their own 1 024-entry LRU keyed by path + mtime + size; a cached answer shows at once on
  the Mac.
- **Setting.** *Settings → Viewer → "Show a badge on AI-generated images"*, on by default (owner,
  2026-10-11). Stored inverted as `kSettingHideAiBadge` (bit 14 of the view flags; `[view]
  ai_badge` in the Windows ini, `mv.viewFlags` on the Mac), so settings saved before it read as on.
  Off hides the badge at once and stops the probes; no relaunch.
- **Accessibility.** Named "AI-generated" for VoiceOver and Narrator, with the title and evidence
  as its value / help text. Reached by keyboard focus in the chrome's order (Mac: the key-view
  loop; Windows: `Tab` off the end of the command bar, before the canvas). It takes no keys of its
  own: with it focused the router still runs the viewer's commands, as with the command bar.
## Search text (#291)

Every tag searchable, without the AI pack ([16](16-commands.md) "File search"). Code:
[`src/meta/search.h`](../../src/meta/search.h), [`meta_cache.h`](../../src/meta/meta_cache.h),
[`tag_index.h`](../../src/meta/tag_index.h); tests `mv_tests "[search]"`.

- **The fields.** `search_facts_of` builds one list per file from the read model, in "why"
  order, no empty values, no repeats (a value already inside an earlier field is dropped, so
  "Canon" does not repeat "Canon EOS R5"): camera (`summary::camera`, plus a make the camera line
  lacks: "NIKON CORPORATION"), lens, made-with, software (EXIF `Software`, XMP `CreatorTool`, a
  clip's software), title (XMP `dc:title`, IPTC object name and headline, a clip's `title`),
  caption (XMP `dc:description`, IPTC caption, EXIF `ImageDescription`, a clip's description or
  comment, the PR 12 user comment), each keyword (XMP `dc:subject`, IPTC keywords, a clip's
  keywords), creator (EXIF `Artist`, XMP `dc:creator`, IPTC by-line, a clip's artist / author).
  Camera placeholders ("OLYMPUS DIGITAL CAMERA", "SONY DSC") and blanks make no field. XMP
  sidecars count, as everywhere.
- **No place names.** The Places add-on names places and answers `portugal` through its search
  provider ([27](27-places.md), [25](25-open-addons.md) §7); the app links no geocoder (owner,
  2026-10-11). The facts keep the coordinates (`summary::where`) for its `locations_in`.
- **The fold** is `core/fold.h`, the hosts' name rule (decompose, drop marks, lowercase; ß, æ, ø,
  ł stay). Header-only so the AI pack folds with it too. The fields are folded and joined by
  U+001F, so a word never spans two fields and a match names its field.
- **Matching:** every typed word must be found somewhere in the file's folded fields; the "why"
  is the field the first word matched in ("Canon EOS R5", "ChatGPT"), cut at 48 characters. One
  folded letter matches nothing (a single key would light up every camera make).
- **The read** for search is bounded: `read_search_facts` parses the file's first 512 KB (where
  JPEG APPn, PNG chunks, WebP chunks and the HEIF meta box live; a HEIF / AVIF cut inside its
  mdat is handed to Exiv2 with that box ending at the cut, or Exiv2 reads nothing), retries a TIFF / RAW on the pane's
  8 MB when the head held no tags, reads a clip through libavformat, and overlays the sidecar.
  No write-target probe. On a 6 MP camera JPEG: 0.19 ms, against 10.9 ms for the pane's full
  `meta::read` and 0.09 ms for `read_date_taken` (`mv_tests "[.perf-search]"`, M-series Mac,
  warm cache).
- **`meta_cache.db`** (SQLite, WAL) next to the thumbnail cache: one row per file, valid while
  path, size, mtime and `kSearchFactsVersion` match. It holds the fields and their fold, date
  taken, the position and the AI flag, and (#405, `kSearchFactsVersion` 2, cache schema 2) the
  rating, colour label, ISO, aperture, focal length and exposure time as numbers. Those numbers
  are never search fields: a word search for "400" does not return every ISO 400 frame. Cache
  schema 3 adds `duration_ms`, a clip's or audio file's length from the header the search read
  already opens (`avformat_find_stream_info`, bounded; no decode, no extra open), for the AI
  pack's `assets.duration_ms` and so the phone's catalogue. The column is added in place
  (`DEFAULT -1`): rows survive, a still's row is served as before, and only a clip whose row
  predates it is read again, once. Cache schema 4 (#832, Clear-out) adds `width`, `height` (the
  picture as shown: a still's EXIF orientation 5–8 or a clip's quarter-turn display matrix swaps
  them), `audio` (a clip's sound track: 1 / 0, −1 for a still) and `software` (Software,
  CreatorTool, QuickTime's software key, the container's `encoder`), the same way (`width
  DEFAULT -1`); every row from before it, still or clip, is read again once. A damaged or foreign file (not a database, another schema,
  or corruption found by a later write) is deleted and made again (it is a cache); a file another
  process has locked (a second window) is busy, never deleted, and an open that fails is retried
  at most every 30 s. Rows of files gone from a folder are dropped when the folder is seen again
  (a file only hidden by a setting keeps its row); a folder never revisited keeps its rows, as the
  thumbnail cache keeps its thumbs (about 0.5–0.9 KB a file, path included). A PR 12 write that lands in a sidecar drops the file's row (`tag_index::invalidate`
  on the Mac, `mv_folder_forget_tags` on Windows), since the file's own stamp cannot tell.
  Nothing in it leaves the machine (rule 6).
- **The folder pass** (`tag_index`) keeps the facts of the folder on screen in memory. A folder
  seen before costs one `SELECT` and no file reads; otherwise each file is read once, ever. It
  runs as background-queue chunks of 32 files, so every view job and the ±2 prefetch go first.
  Between files it steps aside for the view: a view-tied job waiting for a worker gets the pass's
  worker (the chunk re-queues itself where it stopped), and while one runs (the photo's full
  decode, the prefetch; `job_system::foreground_running`) or the viewer is presenting
  (`g_present_busy` / `mv_present_set_busy`) it waits. A relist of the same folder reuses the rows
  already in memory (one `SELECT` per folder). It starts only once the item on screen has its first image (Mac: the
  0.2 s folder timer sees `showing_still`, or a second has passed for a clip; Windows: the
  selected stop's `IMAGE_OPENED`, or the first tag search). Sorting by date taken starts it at
  once, as the date scan did, and the listing re-sorts once, when the pass ends (both hosts).
- **Date taken rides the same pass.** The sort keys come from the facts, so a folder costs one
  read per file, not a date read and a tag read, and a folder seen before sorts by date at once.
  On a folder never seen, each key costs the 0.19 ms search read instead of the 0.09 ms date
  read.
- **Served to add-ons:** the host table's `tag_facts` (the AI pack's schema 4 and 5,
  [17](17-local-ai-search.md)) and, through #348, `location_of` / `locations_in` for the Places
  provider read the same cache.

## Writing

[`src/meta/write.h`](../../src/meta/write.h). Single file, one change set at a time; worker
threads only.

**Fields:** rating (1–5, −1 rejected; 0 or remove clears every rating tag), EXIF orientation
(1–8), user comment (UTF-8; `""` removes), and — from PR 29 — **any one EXIF / IPTC / XMP tag**
by its full Exiv2 key (set or remove, in Exiv2's string form), plus the capture date written to
every tag that holds it (EXIF `DateTimeOriginal` always and `DateTimeDigitized`; XMP
`exif:DateTimeOriginal`, `xmp:CreateDate`, `photoshop:DateCreated`).

Ratings are a keyboard cull: numpad `0`–`5` or `Ctrl+Shift+0`–`5`. The number row stays
fit/100 % ([16-commands.md](16-commands.md)). Issue #207 adds the rest of a cull on the same
writer: `X` toggles reject (rating −1) and numpad / `Ctrl+Shift` `6`–`9` set the colour label
(`U` clears it), which is the one tag XMP `xmp:Label` (a PR 29 tag edit, `shell::label_fields`)
in Lightroom's words. The read model carries it as `summary::label` (the sidecar wins) and the
summary card as a "Label" row. View ▸ Show filters the listing on them (Picks, Not rejected, a
colour; [16-commands.md](16-commands.md) "Status, sort, filter, typeahead"), from
`read_cull_marks` below.

**Where a change lands** (`write_target_for`, decided by magic bytes and structure):

- **A plain JPEG is edited in place** through Exiv2's parsed structure, so untouched tags —
  maker notes included — carry over. The new bytes are re-read and **checked against the
  original before anything is replaced**: untouched EXIF / XMP / IPTC values, the thumbnail,
  the ICC profile and every non-metadata JPEG segment must match, or the write fails
  (`internal`) and the original is never touched. Rating goes to XMP; EXIF rating tags are
  updated only where the file already had them, so a rating never grows IFD0.
- **Everything else gets an XMP sidecar** (`IMG_1234.CR2` → `IMG_1234.xmp`; a name with no
  extension gets `.xmp` appended), merged with any sidecar already there: camera RAW, HEIC/AVIF,
  TIFF, PNG, WebP, BMP/GIF/ICO, video, and a JPEG with an MPF table or bytes after its final EOI
  (a motion photo). The original is never opened for writing.

Per-tag access (`access_of`): `editable` (set and remove), `via_sidecar` (set only; the value
goes to the sidecar under its XMP name), `read_only` (structure, maker notes, computed or
container rows). The pane's column uses `row_access`, which is `read_only` for every row that
is not Exiv2's own EXIF / IPTC / XMP (C2PA, PNG text, ICC, raw XMP, container, computed).

**Atomic replace** goes through the `io` replace port
([`src/io/replace.h`](../../src/io/replace.h)): Windows writes a same-directory temp,
`FlushFileBuffers`, then `ReplaceFileW` (preserves ACLs, attributes, and the original on
failure); macOS writes a same-directory temp, `F_FULLFSYNC`, then `rename(2)`. Never an
in-place rewrite.

**Revert:** before the first write to a file in a session, its metadata is snapshotted to a
host-owned local store — the three fields, a JPEG's metadata segments byte for byte, and the
sidecar as it was. "Revert metadata" restores every tag. If a due snapshot cannot be written,
nothing is written to the file. Each write also records the sidecar as it left it (absent, or
the BLAKE3 of its bytes); revert refuses with `io`, replacing nothing, when the sidecar has
changed since — `IMG_1234.HEIC`, `.MOV` and `.CR2` share `IMG_1234.xmp`, and Lightroom or
darktable may have edited it. Nothing logs a path.

Errors: `invalid_arg` (value out of range, non-UTF-8 comment, a field this file cannot hold),
`io` (unreadable, not replaceable, changed under us), `corrupt` (a JPEG Exiv2 cannot parse),
`internal` (the post-write check failed; the original is intact).

### The Location row (#352, owner 2026-10-12)

Summary's **Location** has **Edit** (it was *Remove*). The field starts with the coordinates
(`format_location_input`, "38.7979, -9.3907") and takes what `meta::parse_location` reads, the
same on both hosts (Mac bridge `mv_chrome_meta_parse_location`; Windows chrome through
`mv_meta_parse_location`, [14-abi.md](14-abi.md)): decimal degrees with signs or N/S/E/W on
either side, in either order when lettered; degrees-minutes[-seconds] with `°′″`, `º’”`, ASCII
`'` `"` `''`, or spaces. Minutes and seconds under 60, latitude within ±90, longitude within
±180; a sign and S/W together are refused. A line under the field shows the point Save will
write, or why not. Return saves, Esc cancels; the field owns its keys (a text focus, as every
pane field). **A blank save removes the location**, after a confirmation — "Remove location
from this file?" / "Revert all can bring it back until you quit MediaViewer. It also undoes
your other changes to this file.", Remove (destructive) and Cancel (default, Esc): a native
alert on the Mac, an in-pane box on Windows (a `ContentDialog` needs a top-level window; the
pane is an island, as Settings' confirmations are). The second line is what *Revert* (above)
does: the session's snapshot puts every tag back as it was before the first write, and the
button lasts until the app quits (or a revert is used; it refuses if another app has since
changed the sidecar). Esc on the confirmation closes it and leaves the field open with its
text, on both hosts. Saving the starting text untouched writes nothing: that text is rounded
to 6 decimals, so comparing the parsed point with the file's would count it as an edit.

The write is `write_fields::location`, through the same checked writer and sidecar rule:

- **Plain JPEG, in place:** EXIF `GPSLatitude` / `GPSLongitude` (+`Ref`) as degree / minute /
  second rationals (seconds to 1/10000), `GPSVersionID` 2.3.0.0 when absent; the JPEG's own XMP
  `exif:GPS*` copies follow where it has them. An existing sidecar is kept in step.
- **Everything else, sidecar:** XMP `exif:GPSLatitude` / `GPSLongitude` in XMP's `DDD,MM.mmmmmmk`
  form, `exif:GPSVersionID`. The original — RAW, HEIC, a clip, an MPF JPEG — is never opened for
  writing; the read model puts the sidecar's position over the file's (`overlay_sidecar`).
- **Altitude** is written only when given (the editor never gives one), so changing latitude /
  longitude keeps the file's altitude, EXIF or sidecar.
- **Remove** drops every EXIF `GPSInfo` tag and every XMP `exif:GPS*` property the write reaches.
  A sidecar cannot take a fix out of an original, so `location_rights_of` offers no remove when
  the position is the original's own and the file is written through a sidecar; the row says so,
  and its Edit still overrides the position in the sidecar.

After a write the host re-reads the record as for any tag: the Summary row, All tags,
`summary::where` and anything drawn from it (the place label and map) update together.
Tested in `mv_tests "[location]"` (the parser; JPEG, sidecar and MPF round trips; the RAW corpus
with each original's hash unchanged).

**Lossless rotate** writes orientation (or a lossless JPEG transform) and then calls
`mv_folder_forget` so the navigation LRU does not republish the old pixels
([14-abi.md](14-abi.md)).

**The selected file's stamp** (path, size, mtime: the key records and edits are filed under) is
the folder listing's, never a stat on the UI thread. A write moves it before the watcher
relists, so its job stats the file on the worker and the host keys by that stamp until the
listing catches up (Windows `shell/listing_stamp.h`; the Mac patches its own listing).

**Export carry** (`read_carried`): for a re-encoded export of a non-JPEG/PNG still, EXIF is
rebuilt as a TIFF block and XMP as a packet from what Exiv2 read — structural IFD0 tags left
out, orientation written as 1, maker notes kept only while the block fits one APP1 segment.

### What this file reveals (#604)

The Summary opens with **What this file reveals** when the file gives anything away: one row per
kind, in plain words, with the value. Kinds (`meta::privacy_kind`): where it was taken, a GPS
route in the clip's telemetry, place names, owner, creator, copyright, camera and lens serials
(all-zero serials are not listed), maker-note identifiers (a maker-note tag named for a serial
or owner), file paths in any tag (Photoshop/Lightroom history, ingredients), edit history, AI
prompts and generation parameters (PNG text, the AUTOMATIC1111 `parameters` block), the Content
Credentials signer, and an EXIF thumbnail that shows another picture or another shape (a
crop the editor did not carry into the preview). The rows come from the read model already in
the pane (`privacy_findings`, pure), plus one decode for the thumbnail, so they cost one pass
on the pool after the record is in (`shell/meta_trust.h`, both hosts), only while the pane is
open; the pane's open time and the read are unchanged (`[.perf-meta]`).

Two ways out, both offered only when they can finish the job:

- **Remove** on a row goes through the writer like any tag (one `write_fields`, the checked
  in-place rewrite, Revert all). It shows only when every tag of the row is editable in the
  file itself: a plain JPEG. A row's GPS uses the Location row's confirmation (#352) and its
  rights: an MPF JPEG's position is copy-only, as above.
- **Save a copy without these** writes `NAME (shareable).ext` beside the file (then `(2)`…,
  never over anything) and never opens the original for writing. The copy is the same bytes
  with surgery in place: IFD entries removed and their values zeroed, the GPS IFD blanked, XMP
  re-serialised by Exiv2 and padded to its old length, C2PA stores zeroed (JPEG APP11) or
  retyped `free` (BMFF), PNG text chunks dropped with their CRCs. Containers by magic, never by
  extension: JPEG (with MPF secondary images and a motion-photo trailer), PNG, TIFF and
  TIFF-shaped RAW (IFD0 and the Exif IFD; IFD1 and the maker note are never moved), HEIF/AVIF
  (Exif and XMP items, `iloc` construction 0 and 1), CR3 (CMT1/2/4), MP4/MOV (`©xyz`, `©aut`,
  QuickTime `keys`/`ilst` location and author). A sidecar is written beside the copy without
  the same keys. The copy is read back and scanned; if anything it set out to drop remains it
  is deleted and the notice says so. Rows a copy cannot drop either (a clip's telemetry route,
  a maker-note serial in a RAW) show no button; a footnote says they stay in a copy too.
  The parsers are `meta/strip.h` (`mv_meta_parse`, no Exiv2) and fuzzed by `fuzz_meta_strip`.

Tested in `mv_tests "[privacy]"` (a camera JPEG with every kind, Remove in place, the JPEG and
SD PNG copies, HEIF, clip and CR3 surgery, damaged input) and on real iPhone, Sony and
Lightroom JPEGs.

### Geotagging from a GPX track (#813)

**File > Geotag from GPX Track…** (`Ctrl+Shift+G`, command `geotag_gpx`) takes the marked
files (or the gallery's range), else every file in the folder, and a `.gpx` track log, and
writes each file's position from where the track was when it was taken. Remote folders and
(Mac) write-protected places are left out; audio and documents are dropped by the core.

- **Parser** (`src/meta/gpx.h`, pure, in `mv_meta_parse`): GPX 1.0 and 1.1, `trkpt` / `rtept`
  with a `<time>` (waypoints only when no track point has one); namespace prefixes, comments,
  CDATA, multiple tracks and segments, unsorted points (sorted; one fix per instant, the first
  wins), missing or unreadable elevation. Hand-rolled, no new dependency, capped at 8 M points;
  a file without `<gpx>` is `unsupported_format`. Fuzzed by `tools/fuzz/fuzz_meta_gpx.cpp`
  (seeds `tests/data/seeds/gpx/`).
- **Times.** GPX times are UTC. A file's capture time is the existing accessor
  (`summary::date_taken_key`, the wall clock read as if UTC; this feature does not change how
  capture time is read) plus its zone, taken from the file when it says one: a still's
  `OffsetTimeOriginal` / `OffsetTimeDigitized` / `OffsetTime`, or the zone on its XMP date; a
  clip's from the container date its wall clock was read from (QuickTime's `creationdate` with its
  zone, else `creation_time`, UTC). A file
  that says nothing is read in the **camera time zone** the sheet shows (default: this
  computer's zone at the track's start). The preview counts how many times came from each.
- **Camera clock offset** is added to every file's time ("+1:02:03", "-45s", "2h", "1h 5m").
  **Set from a photo**: pick a file and say where it was taken (anything the Location row
  reads); the offset is what puts the photo's time at the moment the track passed nearest that
  point (each leg projected; of near-equal passes, the one nearest in time to the camera wins).
- **Matching** (`gpx::locate`): the two fixes either side, interpolated linearly in time
  (latitude, longitude across the antimeridian, and elevation when both have one), when both
  are within the **furthest from a fix** setting (default 5 minutes); else the nearest fix if it
  is within that; else the file is in a gap, or outside the track.
- **Preview first.** Nothing is written until **Write N Locations**. The sheet shows the track
  (points, span, zone), the counts — to write (and how many replace a position), already located
  (skipped by default), unmatched (outside / in a gap), no capture time, unreadable — the files
  to be written grouped by place name in time order, and every file with its time, zone and
  verdict. Place names come from the Places add-on through the slot host
  (`provider_labels("place:")`, never `src/geo` from the core); without it the groups are
  unnamed. **Replace positions files already have** is off by default.
- **Writing** is `write_fields::location` per file, the same checked, atomic writer and sidecar
  rule as the Location row (altitude written when the track has elevation), on a worker
  (`meta::geotag::write_plan`), cancellable between files, reporting progress.
- **Undo** (**Undo Geotag**, `⌘Z` / `Ctrl+Z` in the sheet) takes the whole last write back, in
  reverse: a file whose first write this session was the geotag, and that nothing has written
  since, is restored byte for byte from its session snapshot (`meta::revert`); any other gets its
  previous position written back, or its position removed if it had none, so a rating given
  after the geotag stays. Undo is held until the next
  geotag write or the app quits.
- **The hosts.** Both call `abi/geotag_session.h` (JSON in, JSON out; one op at a time;
  the parsed track cached by path, size and mtime; facts by the file's stamp and its sidecar's,
  read on up to four threads). Windows
  through `mv_geotag_*` ([14-abi.md](14-abi.md)), the Mac through `mv_chrome_geotag_*`. The Mac
  sheet is `GeotagSheet.swift`; Windows is `IslandHost.Geotag.cs` (a sheet flyout; `Ctrl+O`
  track, `Ctrl+Enter` write, `Ctrl+Z` undo, Esc closes). After a write or undo the host drops
  what it cached for those files (records, tags, cull marks) and re-reads the one on screen.
  The answer carries each file's stamp before and after, read on the worker, so edits filed by
  stamp follow the file (Windows through `chrome_cmd_geotag_changed`).

Tested in `mv_tests "[gpx]"` (parser, times and zones, offsets, interpolation, gap,
antimeridian, the plan, set-from-a-photo, JPEG write and undo byte-exact) and, on the Mac,
`"[geotag]"` (the session: preview grouping, write, undo, offset, errors).

## Overlays that fall out of the read model

These read the already-parsed `metadata` — no file I/O on toggle
([16-commands.md](16-commands.md)):

- **On-canvas info (`O`)** — filename, index, dimensions, then camera, exposure and date lines
  (`overlay_*_line`; an empty line is not drawn).
- **AF-point quads (`Shift+O`)** — from maker notes ([`src/meta/af.h`](../../src/meta/af.h)):
  Canon `AFInfo2` (in-focus / selected points), Nikon `AFInfo2`, Sony `FocusLocation`, Fujifilm
  `FocusPoint` and EXIF `SubjectArea`. Stored-grid boxes are mapped through exactly the
  orientation the decoder already applied (`displayed_af_points`). Off by default. The Canon
  Y-axis sign has not been checked against a real Canon file.
- **Zoom to AF point (`Shift+Z`)** — the same quads, as a camera target: 100 % centred on the
  in-focus point (`shell/af_focus.h`), carried through the edit map. A focus check in one key.
- **Eyedropper (`Shift+I`)** — a one-pixel readback on demand, sRGB 8-bit + hex; `Ctrl+C` copies
  the colour while it is on.
- **Sort by date taken** — sort key 4 of `mv_folder_set_sort`. The keys come from the folder's
  tag pass ("Search text" above): one bounded read per file, once ever (meta_cache.db); until a
  stamp lands the file sorts by mtime, and the listing re-sorts when stamps arrive. Camera stamps
  carry no zone, so the key is the stamp read as UTC. A Photos library item's key is its
  `creationDate`.
- **Rating and label for the cull filter** (issue #207) — `read_cull_marks` reads the rating and
  `xmp:Label` alone (`io::cull_marks`: −1..5 and Red / Yellow / Green / Blue / Purple, or
  "other" for another app's word), on a worker, once per file: the same 256 KB head as
  `read_date_taken` (8 MB only when the head does not parse), then the sidecar, which wins as in
  `read`. A clip is its sidecar. An in-file rating past the head (another app's PNG with XMP after
  the pixels) is not seen; this app writes those formats' ratings to the sidecar. Cached by
  (path, mtime, size): in the session on Windows, in the Mac host's `meta_store`; a write this app
  makes drops its file's entry, because a sidecar write leaves the file's own stamp alone.

## Not built

- LibRaw-specific camera fields (white-balance coefficients, colour matrices) and libheif
  auxiliary items (depth maps) in the read model.
- Writing back to the Windows Property System.
- Batch metadata: date/time shift across a selection, copy metadata to many, filename
  templating. (A one-file shareable copy is built: "What this file reveals" above.)
- Writing coordinates by dropping a pin on a map. (Coordinates are written by the Location
  row and from a GPX track, above; the map pin itself is read-only, from the Places add-on:
  place label, coordinates and an offline map at the foot of the pane,
  [27-places.md](27-places.md); decision log 2026-10-11.)
- Geotagging from other track formats (KML, NMEA, FIT); GPX only.
- Keywords as a feature. (Colour labels and a filter on them are built, issue #207.)
