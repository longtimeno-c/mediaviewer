# 04 — Image Pipeline

How stills are identified, decoded, colour-managed, shown progressively, tiled, prefetched,
paired, listed, thumbnailed and animated.

## Format coverage and which library owns each

Formats are identified by **file signature (magic bytes)**, never by extension
(`codec::probe`, [`src/codec/format.h`](../../src/codec/format.h)). The directory listing
filters by extension only to decide what is a candidate; decode always probes.

| Family | Formats | Library |
|---|---|---|
| JPEG | baseline, progressive, 12-bit, arithmetic | **libjpeg-turbo** (also DCT-domain scaling) |
| PNG / APNG | 8/16-bit, all colour types, animation | **libspng** (APNG frames: `codec/apng.cpp`) |
| BMP | | own reader (`codec/bmp.cpp`, `codec/dib.cpp`) |
| GIF | incl. animation | **giflib** |
| WebP | still, animated, lossless | **libwebp** (+ demux) |
| TIFF | tiled, striped, multi-page (pages with `Ctrl+PageUp/PageDown`) | **libtiff** |
| ICO | largest entry, ranked by the payload's own dimensions; every size a page | own reader (`codec/ico.cpp`) |
| HEIF / HEIC | HEVC-coded stills, grids, sequences; several top-level images are pages | **libheif** + **libde265** (Windows OS codec first for eligible stills, below) |
| AVIF | still + animated | **libavif** + **dav1d** |
| RAW | CR2/CR3, NEF, ARW, ORF, RAF, RW2, DNG, … | **LibRaw** (OpenMP) |
| PDF | every page, `/Rotate` applied, on white | the OS: **CoreGraphics** (`codec/pdf_mac.cpp`), **Windows.Data.Pdf** (`codec/pdf_win.cpp`) |
| DOCX | every page; text, styles, lists, tables, pictures, shapes, columns, headers, footnotes (below) | own layout (`codec/docx.cpp`) over **HarfBuzz** + **FreeType** (`codec/text.cpp`), fonts found by CoreText / DirectWrite (`codec/fonts_*.cpp`) |
| PPTX | every slide; backgrounds, master and layout art, placeholders, shapes, pictures, groups, tables, text (below) | own layout (`codec/pptx.cpp`) over the DOCX path (`codec/doclayout`, `codec/text.cpp`) |

That is the shipped set: JPEG, PNG, BMP, GIF, TIFF, WebP, HEIC/HEIF, AVIF, ICO, RAW, PDF, DOCX and PPTX.

**PDF** (`%PDF-` in the first 1 KiB) renders through the OS, so no PDF library ships. A page is
`kPdfLongEdge` (3200) px on its long edge in sRGB on white; the first pixel and the thumbnails
ask for `kPdfPreviewEdge` (1024) through `decode_preview`, and the full page refines it. A file
that needs a password is the locked card (`codec/card.h`), one page; one locked only by an owner
password renders. Windows renders each page to an in-memory BMP that the bundled BMP reader
takes, waiting on the WinRT operation from the worker with a 30 s ceiling. Zoom past the render
size is a resample of the 3200 px page, not a re-render.

**DOCX** (a zip whose first parts are an Office package's; `word/document.xml` must exist) is laid
out by `codec/docx.cpp`: readable pages, not a Word replica. It reads the styles (docDefaults,
`basedOn` chains, theme fonts and colours), numbering and relationships, then the body: paragraphs
and runs (font, size, bold, italic, underline, strike, colour, caps, super/subscript), alignment
incl. justify, indents, spacing, line spacing, numbered and bulleted lists, tabs, line / column /
page breaks, and tables (grid widths, spans, borders). Sections keep their page size and margins and
start on a new page, an even or odd page, the next column or continuously; `w:cols` lays a section
in equal or explicit-width columns with an optional rule, balanced before a continuous break.
Headers and footers (default / first with `titlePg` / even with `evenAndOddHeaders`, inherited
section to section) sit at the `pgMar` header and footer distances and push the body when taller;
`PAGE` and `NUMPAGES` fields (`fldSimple` or `fldChar`/`instrText`) draw the number, the count
filled in when the page is painted. Footnotes go to the foot of the page whose line cites them,
under a short rule, shrinking that page's body; one that does not fit moves whole to the next page.
Endnotes follow the body. Pictures and DrawingML shapes (`wps:wsp`: rect, roundRect, ellipse,
lines; fill, outline, theme colours) draw inline or float at their `wp:anchor` (page / margin /
column / paragraph, offset or aligned); square, tight and through wraps take their box out of the
lines beside it (both sides, left, right or the larger), top-and-bottom skips the band, none and
behind-text overlap. Text boxes lay their `txbxContent` paragraphs inside the shape; the
`mc:AlternateContent` choice is taken when it is one of these, else the VML fallback (`v:rect`,
`v:roundrect`, `v:oval`, `v:shape` with `v:textbox` / `v:imagedata`). A `w:bidi` paragraph is
right-aligned by default with its indents mirrored; each line is reordered by a compact Unicode
bidi subset (weak types, neutrals, implicit levels, L1/L2 — no explicit embeddings) and Arabic and
Hebrew words are shaped right to left. Not drawn: comments, grouped shapes and drawing canvases,
charts and SmartArt (a grey box), wrap polygons. The paragraph, line-breaking, bidi and shape code
is `codec/doclayout`, kept free of WordprocessingML for the other Office formats. Text is shaped by
HarfBuzz in unhinted font units, so layout is in points and the page count does not depend on the
drawing size; FreeType draws it. Fonts
are found by family through the OS (`codec/fonts.h`), with metric-compatible substitutes (Calibri →
Carlito → Helvetica Neue / Arial …) and a per-platform fallback list for missing characters (CJK,
Greek …). The file bytes are read by the reader `image/pipeline.cpp` installs before main
(`text::set_font_reader`); `codec/` does not open the file. The whole document is laid out once;
only the pages asked for keep a draw list (`decode_docx_pages`). The zip reader caps every entry at
64 MiB and the XML reader refuses a DOCTYPE, so neither can be made to explode; the layout caps
objects (4096), columns (16), floats on a page (256), sections, notes and nesting.
**PPTX** (issue #429; a zip whose first parts name `ppt/`, or, when `[Content_Types].xml` comes
first, whose central directory names `ppt/presentation.xml`; `codec/probe.cpp`) is drawn by
`codec/pptx.cpp`: a slide a page at the presentation's slide size, readable slides rather than a
PowerPoint replica. It reads the slide, its layout, master and theme: the background (solid, a
gradient's first stop, a picture), the master's and layout's own art under the slide's (unless
`showMasterSp` is off), placeholders taking position, insets and text styles from layout and master
(`txStyles`, `lstStyle` levels, presentation `defaultTextStyle` for other text), shapes (rect,
roundRect, ellipse, lines and connectors; any other geometry as its box) with fills, outlines and
`p:style` references, pictures, groups, tables, and text with runs, alignment, indents, spacing,
bullets and automatic numbers, tabs, right-to-left paragraphs, the slide number field, anchoring
and `normAutofit`'s font scale; theme colours through the master's colour map with the DrawingML
modifiers. Not drawn: rotation, custom geometry, effects, charts, SmartArt and media (a grey box),
notes, comments, crops. Only the slide drawn is parsed, so page 250 costs one slide, not 250; a
slide that will not read is a white page and the others still draw.
TIFF-container RAWs probe as `tiff` and are reclassified by `looks_like_raw`.

The registry is `codec::decode` in [`src/codec/decode.cpp`](../../src/codec/decode.cpp): one
`switch` on `format_family`, one TU per family. Adding a format is one file plus one registry
line. Animated sources have a parallel `open_animation` dispatch (GIF, WebP, APNG, HEIC
sequences, animated AVIF).

HEIC decode uses libde265 (a hard dependency of libheif); libheif is built with default
features off so no x265 encoder is linked.

### OS codec (HEIC only)

`codec::try_os_decode` runs before the bundled decoder; the policy is in
[`src/codec/os_decode.h`](../../src/codec/os_decode.h):

- Only HEIC stills are offered to the OS codec. Every other family always uses the bundled
  decoder.
- On Windows a HEIC goes to WIC only when WIC can match the bundled result: one HEVC-coded
  still (`hvc1` or `grid`), 8-bit, no alpha, not PQ/HLG, colour either an embedded ICC or
  sRGB-in-effect nclx. It also requires WIC's HEIF decoder **and** a registered HEVC decoder
  MFT. Anything else (Display P3 nclx, 10-bit, sequences) is bundled. A file with several
  pages (top-level images) may take WIC for page 0: WIC's frame 0 is the primary, the size
  check guards it, and `inspect_heic` supplies the count. Pages past 0 are always libheif.
- Any OS failure other than cancellation falls through silently to libheif, which then judges
  the file.
- On macOS `try_os_decode` always declines (ImageIO is not wired), so HEIC is always libheif.
- `MV_OS_CODEC=0` forces the bundled path (tests use it to stand in for a clean machine).

## Progressive display — the perceived-speed trick

First pixel is never the full decode. For the item on the canvas
(`image::decode_first_pixel`, [`src/image/pipeline.h`](../../src/image/pipeline.h)):

1. **Navigation LRU hit** — the decoded texture is republished immediately (see Prefetch).
2. **Embedded preview.** A RAW's embedded JPEG (`decode_raw_preview`); a HEIC's largest
   thumbnail item (`decode_heic_thumbnail`, only when smaller than and the same shape as the
   primary).
3. **DCT-scaled JPEG.** libjpeg-turbo at 1/4 scale (`decode_jpeg(..., scale_denom = 4)`).
   Formats without a cheap preview, or previews under 16 px on a side, skip to the full decode.
4. **Full decode.** For a still of 2048×2048 or more without an embedded preview, the top level
   is uploaded and published first (`mip_limit = 1`), then the mip chain.
5. **Cross-fade** preview → full over 80 ms (`canvas::crossfade`,
   [`src/canvas/refinement.h`](../../src/canvas/refinement.h)), smoothstepped and driven by
   elapsed time. When the mean luma of the two differs (a RAW's embedded JPEG versus LibRaw's
   render measured 7–41 levels apart), the fade stretches linearly from 80 ms at ≤6 levels to
   250 ms at ≥40.

A clip opened on a search moment shows its cached JPEG-512 (the moment's row, else the poster)
as a placeholder while the player seeks.

Prefetched neighbours never take the preview step; they decode straight to full resolution.
RAW decodes on the selected image use `raw_foreground_threads()` (leaving processors for the
present loop, capped by `raw_thread_ceiling()`); prefetch uses one thread. Both platforms build
LibRaw from the overlay port in `tools/vcpkg/ports/libraw`, whose `openmp-color.patch` runs
black scaling, colour conversion and the output copy in parallel (pixels unchanged). On the Mac
the dynamic manifest reaches it through `tools/mac/dependencies/vcpkg-configuration.json`;
before #287 it built the stock port and those loops ran single-threaded there.

**Orientation is applied on the display path.** EXIF/container orientation is honoured; untagged
is identity. RAW and JPEG are decoded already rotated; TIFF is not
(`metadata::display_orientation` records which was applied). The original's pixels are never
rotated on disk by viewing; the lossless rotate command *writes* orientation (see
[06-metadata.md](06-metadata.md)).

## Tiled pyramid for large images

[`src/image/tiles.h`](../../src/image/tiles.h). Above 64 MP — or wider/taller than the 16384
texture limit — a still is not one texture:

- **CPU pyramid:** floor-half Mitchell levels built once on the decode worker; level 0 is the
  decoded image itself.
- **Overview:** the first level whose long edge is ≤ 2048, with its full mip chain, is
  uploaded with the publish and stays resident, so a fast zoom-out is blurry, never blank.
- **Tiles:** every finer level is split into **256×256** tiles, each a 260×260 texture
  (2-texel clamped border for bilinear and Catmull-Rom across seams) with one extra mip.
- The render thread marks the tiles visible at the current LOD plus a **one-tile ring**
  through lock-free per-tile states; the session's `tile_service` thread builds and creates
  them — 4 per 16 ms tick, at most 24 in flight — and the render thread draws ready tiles coarse
  to fine (up to two levels above the LOD) over the overview. Once every on-screen tile at the
  LOD is ready, the coarser levels and the overview are hidden and are not drawn: the base pass
  paints only the background (`blitter::draw_background`, no texture fetch) and the LOD's
  tiles go over it (`tile_set::covers_view`, issue #164). It never waits on the service and
  never creates a texture.
- **Drawing tiles** (`gfx::blitter::draw_tiles`): every tile's record (content origin, level
  scale, content size) is written into one dynamic per-instance vertex buffer with a single
  `Map(WRITE_DISCARD)` per frame (1024 records per map; a frame with more maps again), then
  each tile is one `DrawInstanced(6, 1, 0, i)` with its own texture bound. No per-tile
  constant-buffer rename (issue #164). Windows only: the Mac host has no tiled path yet.
  The service sleeps on an atomic poke count with no timeout (0 wakeups on a still); a tile
  request, a new set, and dropping a set's last outside handle each poke it.
- Resident tile VRAM is capped at **256 MB** (~750 tiles), LRU-evicted, separate from the
  viewer LRU.
- A tiled image is not kept in the navigation LRU; a revisit decodes again. Its CPU pyramid
  (≈ one third over the decoded RGBA; 533 MB for 100 MP) is held only while it is current.

Native entry points: `tiles_frame` / `tiles_stats` in [`src/abi/native.h`](../../src/abi/native.h).

## Prefetch

On `mv_folder_select` the core bumps the view generation, publishes an LRU hit or starts the
open, then prefetches the neighbours **at full resolution** in the order `+1, −1, +2, −2`
(`submit_prefetch`, [`src/abi/abi.cpp`](../../src/abi/abi.cpp)), skipping any already in the
LRU. Thumbnails are generated for every item separately (see Thumbnails). Navigation bumps the
generation, so queued work for an old view is abandoned at its next check.

A neighbour's single-texture create larger than one frame's upload budget waits, decoded and
mipped, while the canvas is panning or zooming (Windows, issue #166;
[03-rendering.md](03-rendering.md) rule 3). The worker:

- creates as soon as the camera settles;
- creates at once if the user lands on that neighbour, because the hand-off makes it the
  selected path and `mv_folder_select` wakes it;
- gives up if the view moves on.

The navigation LRU is sized in bytes: **512 MB** budget, at least 3 and at most 12 entries,
RGBA8 plus a third for mips. `mv_folder_forget` drops one path (used after a lossless rotate
rewrites a file).

## Live Photos and motion photos

A camera dump is full of paired items. Pairing is done at scan time
([`src/io/pairing.h`](../../src/io/pairing.h)) and collapses them into **one navigation
stop**:

| Source | On disk | Detection |
|---|---|---|
| **iPhone Live Photo** | `IMG_1234.HEIC` + `IMG_1234.MOV` | Same stem (ASCII case-insensitive) |
| **iPhone "Most Compatible"** | `IMG_1234.JPG` + `IMG_1234.MOV` | Same stem |

- The still is the primary: it fills the canvas, is the thumbnail, is what is edited and
  exported. The filmstrip shows one entry. `MP4` never pairs.
- **`;`** plays the motion once and returns to the still (`play_motion`); the host opens the
  pair path with `mv_video_open`.
- Ambiguous groups (three files, mixed stems) stay separate: a file is never hidden.
- Two non-ASCII stems that differ only in case stay two stops (the safe failure).
- A pair sits where the first of its two files sat; pairing never reorders the listing.
  Cost is O(n log n) and reruns on every watcher relist.
- Copy, move, drag-out and Recycle Bin act on both halves (host side).

## RAW + JPEG — the other pairing

| On disk | Detection |
|---|---|
| `DSC_0123.NEF` + `DSC_0123.JPG` (any RAW extension + JPEG/HEIC, same stem) | Stem match, ignoring case and the known RAW/JPEG extension sets |

One stop. The JPEG (or HEIC) is first pixel and the thumbnail; the RAW is the secondary,
reachable as `mv_folder_item_pair_path`. A RAW with no JPEG beside it is its own stop, and
`mv_folder_item.flags` bit 1 (primary is a RAW) drives its RAW badge. "Open RAW of pair" / "Open JPEG of pair" are palette commands
([16-commands.md](16-commands.md)). Opening either half selects the pair's stop.

Ambiguous groups degrade to separate stops.

## Companion files — hide, do not navigate

The listing ([`src/io/dir_win.cpp`](../../src/io/dir_win.cpp),
[`src/io/dir_mac.cpp`](../../src/io/dir_mac.cpp)) keeps only files whose extension is in the D5
table, [`src/io/media_extensions.h`](../../src/io/media_extensions.h) (stills, RAW, video, audio,
documents; written once for both platforms and for the pairing and badges in `io/pairing.h`), so
companions are never navigation stops:

| Companion | How it is dropped |
|---|---|
| `.xmp`, `.thm`, `.aae`, `.wav` | Not a media extension |
| `._*`, `Thumbs.db`, `desktop.ini`, `.DS_Store` | Named explicitly |
| Hidden / system attribute (Windows), dot-files (macOS) | Dropped |

This is a listing filter; nothing is deleted. Child folders for gallery tiles also drop NAS/OS
housekeeping folders (`@eaDir`, `#recycle`, `$RECYCLE.BIN`, …; `io::list_subfolders`).

## Sticky zoom

`S` toggles sticky zoom: zoom and pan centre are kept as a fraction of the image when advancing,
instead of refitting. Default off. Camera state only — prefetch and generations are unchanged
([16-commands.md](16-commands.md)).

## Thumbnails / filmstrip

[`src/image/thumb.h`](../../src/image/thumb.h), one implementation for both hosts:
`thumb_pixels.cpp` (decode and box-fit, also linked by the Explorer handler), `thumb.cpp` (the
JPEG encode) and `thumb_store.cpp` (the SQLite index).

- **Spec `jpg512.4`:** a JPEG, long edge 512, never enlarged, ICC → sRGB, EXIF orientation
  applied, and a clip's poster turned by its display matrix ([26](26-photos-library.md)). The
  box-fit weights colour by alpha, and transparency is composited onto `kThumbMatte` (sRGB 36, the
  viewer's dark alpha-case background) before the encode, since JPEG has no alpha; the Explorer
  handler keeps the straight-alpha pixels. `.3` rows regenerate on view. Produced by the same first-pixel ladder (DCT scaling, RAW embedded preview, else a
  decode).
- **Store:** SQLite (WAL) table `thumbs(path, mtime, size, spec, file)`, primary key
  `(path, mtime, size, spec)`, with the JPEG files beside the database in the per-user cache
  folder (`%LocalAppData%\MediaViewer\thumbs` on Windows). A row whose file has gone is a miss
  and is dropped. Bumping the spec regenerates old rows. Every pool thread shares one store, so
  its lock covers one SQLite step on statements prepared once per connection, never a stat or
  a file write. A lookup whose path goes to the chrome stats the file (unlocked); a caller that
  reads the bytes itself (the clip placeholder, the add-on host's `thumbnail_jpeg`) skips the
  stat, and its failed read is the miss (issue #168). Windows drops the row there; the Mac
  placeholder leaves it to the sweep's next verified lookup.
- mtime + size is the identity: a rewritten file of equal length at the same timestamp keeps
  its thumb.
- **Video posters:** `player::poster` software-decodes one frame near the head of the clip
  (single-threaded, no D3D11VA, sample aspect ratio applied) and stores it under the same spec.
- **Clip moments** (AI search results) are their own rows keyed by the path with `#t=<ms>`
  appended.
- The ABI returns a UTF-8 **path** to the JPEG; the filmstrip loads it as a bitmap. Pixels do not
  cross the ABI ([14-abi.md](14-abi.md)).
- Visible-first: a listing queues one thumbnail job per file, the selected one first, then folder
  order, at the **folder** generation so arrow-key navigation does not cancel the filmstrip. The
  tiles on screen jump that queue: `mv_folder_thumbs_visible` puts them at the front of the
  background lane (`job_system::submit_front`; the call made last runs first, and inside one call
  the first index), and the backlog's own job for a tile already made ends without a second
  `THUMB_READY`. On Windows the filmstrip and the gallery report the tiles they realised without
  a thumbnail once per dispatcher tick, only those inside the viewport and each once while it stays
  there (`src.managed/Shared/OnScreenThumbs.cs`): the repeater's scroll cache grows a few tiles a
  frame, and reporting those would put them ahead of the tiles in view. The Mac asks per tile
  (`folder_model::request_thumb`) and has no backlog. A watcher refresh no longer throws away a
  thumbnail decoded under the old listing: it is stored (the cache key is path, mtime and size)
  and only the tile write is skipped, so the refresh's job for it is a hit.
  Measured with `mv_tests "[bench][thumbs]"` (1,500 12-megapixel JPEGs, opened on the middle one,
  40 tiles in view, Ryzen 7 5700X3D, 2026-12-07). Before (tiles not reported): the 40 tiles took
  11.4 to 13.5 s. After: 1.3 to 1.9 s. The first tile is the opened file's, queued first in both
  cases, so it took about 0.5 s either way.
- The Explorer thumbnail handler uses `make_thumb_rgba` pixels directly for a still, and
  `player::poster_frame` over a seekable reader for a clip (#610), so Explorer and Finder show the
  same poster as the filmstrip ([09](09-build-and-test.md#windows-integration)).

### Thumbnail cache upkeep

Issue #612. The cache used to only grow: every edit, rotate or spec bump left the old JPEGs
behind. Now it tidies itself, and Settings → Storage shows it.

- **On store.** `thumb_store::store` writes the new stamp's row, then drops the path's rows of
  any other stamp or spec and deletes their JPEGs (unlocked; a file the chrome still holds open on
  Windows stays for the sweep). A lookup of the new stamp missed, which is what led to the store,
  so the old rows could never be hit again. The issue's draft put this on the next lookup; on the
  store it costs the hot lookup nothing. A clip moment (`#t=`) or a page (`#page=`) is its own
  path and is untouched.
- **The sweep** (`thumb_store::sweep`, `submit_sweep`): one listing of the cache folder (sizes
  and times from the listing, no stat per row), then batches of 256 rows, one lock per batch.
  Rows of an old spec go with their JPEGs; rows whose JPEG has gone go. JPEGs no row names
  (16 hex digits + `.jpg`, nothing else) go once they are a minute old (a `store` in flight
  writes the file before the row). With a cap, the oldest-written JPEGs over it go last. It runs
  at `background_generation` and paces itself like the tag pass ([16](16-commands.md) "File
  search"): a view job waiting for a worker gets this one (the pass re-queues itself, keeping
  its place), and while a view job runs or `mv_present_set_busy` says the viewer pans or plays,
  it waits. Each host runs it once a launch, after the first image is on screen (Windows: the
  session's `IMAGE_OPENED` hook; Mac: `-startThumbSweepIfDue`, when a still shows), and again
  when a cap is set. `stop_sweep` before the pool shuts down; a sweep refuses to start again
  until the store reopens. Logged as counts, never a path.
- **The cap** is off by default (owner, #612): a cap too small would bring back cold thumbnails.
  Settings offers 1, 2, 5, 10 or 20 GB; Windows keeps it in `thumb-cap.txt` beside the theme,
  the Mac in its defaults (`mv.thumbCacheCap`). Oldest-written, not least-recently-used: a
  lookup stays a read, never a write.
- **Clear** (`thumb_store::clear`) deletes every row and every cache JPEG, then vacuums the
  index (best effort). `meta_cache.db` (the search cache, beside it) and anything else in the
  folder are untouched; the open folder's tiles are forgotten so they regenerate on request.
- **Metadata snapshots** (`io::metadata_snapshot_dir`, [06](06-metadata.md) "Undo") are never
  touched by the sweep or Clear: they live in their own folder and are not a cache.
- **Settings → Storage** lists every place with its size (`io::measure_storage`,
  [`src/io/storage.h`](../../src/io/storage.h)): thumbnails, the search cache, clipboard copies,
  metadata snapshots, each add-on with its data (the AI index, Places), add-ons from others,
  add-on settings, and the host's own places (crash reports; on Windows the telemetry spool).
  Measuring walks folders on a worker (Windows: `mv_storage_report_json` from `Task.Run`; Mac:
  `mv_chrome_storage_report` from a detached task). Paths stay with the local chrome (rule 6).

## Animation (GIF / APNG / WebP / animated AVIF / HEIC sequences)

[`src/codec/anim.h`](../../src/codec/anim.h). Treated as a mini video: frames are decoded ahead
into a small ring on the session and pulled by the render thread
(`take_animation_frame`, native only), presented against elapsed time with per-frame delays.

- A delay of **10 ms or less is played as 100 ms**, as Chromium and Firefox do. APNG
  `delay_den = 0` means 1/100 s.
- Loop counts are honoured; when exhausted the last frame holds and presenting stops.
- Frame 0 of the still decode (`decode_gif` / `decode_webp`) is the animation's first pixel;
  later frames are never decoded before the first is shown. Prefetched neighbours never open an
  animation.
- Canvases over 256 MP are refused.
- Each frame is colour-converted with a cached `display_transform` built once per profile.
- When the current item is animated, Space is play/pause and `,` `.` step frames
  ([16-commands.md](16-commands.md)).

## Color

[`src/image/colour.h`](../../src/image/colour.h). The ICC profile (`APP2` / `iCCP` / `colr`) is
read and transformed with **LittleCMS** at decode time. Untagged JPEG/PNG/BMP is sRGB.
Display-referred sources are sRGB-encoded with **no tone map** ([03-rendering.md](03-rendering.md)).

- The **display** path is 8-bit in, 8-bit sRGB out: one LCMS 8→8 transform with its
  precomputed LUT (`cmsFLAGS_HIGHRESPRECALC`, `cmsFLAGS_NOCACHE`), colourimetrically
  ICC → linear Rec.709 → sRGB encode.
- An RGB matrix/shaper profile whose colorants and curves match sRGB within an 8-bit step is a
  **copy-through**. Wide-gamut (Display P3, Adobe RGB) and LUT profiles convert.
- A grey ICC on a greyscale JPEG uses a 256-entry grey → sRGB table.
- Each `display_transform` owns its own `cmsContext` and is built without LCMS's one-pixel
  cache, so one instance is safe from several threads. A small process-wide MRU cache keyed by
  the profile bytes shares them across workers.
- A **broken profile is `corrupt`**, never treated as untagged sRGB.
- PNG `gAMA`/`cHRM` without `iCCP` is not turned into a profile.
- The viewer LRU holds 8-bit sRGB textures. The float linear working space is the edit path
  ([07-photo-editing.md](07-photo-editing.md)), not the viewer blit.

## Mips

CPU Mitchell (B = C = 1/3), separable, filtered in **linear light** then sRGB-encoded,
holding four filtered rows at a time ([`src/image/upload.h`](../../src/image/upload.h)). Each
level is D3D11's size rule `max(1, floor(prev / 2))`. The same decimation builds the tiled
pyramid. Uploads are `CreateTexture2D(IMMUTABLE)` with `D3D11_SUBRESOURCE_DATA` on a decode
worker (free-threaded device).

## The overlay histogram (issue #582)

The upload worker that builds the mips also measures each still's histogram
([`image/histogram64.h`](../../src/image/histogram64.h)): a grid of at most 256 × 256 samples
over the 8-bit display pixels, R, G, B and linear-light luma, packed into 64 bins per channel
in the Adjust pane's layout (`edit::pack_histogram`, which `image/` may not include), plus the
clipped-highlight and crushed-shadow shares at the blinkies' thresholds (sRGB 254+, sRGB 1 or
below). It rides on `gpu_image` / `gpu_image_mac`, so an LRU or still-cache hit carries it and
the `O` overlay draws it with no file read and no reduction on the render thread. It describes
the unedited still; the Adjust pane's histogram is the edited one. Tests: `tests/test_culling.cpp`
(same packing as the pane; clipped share within 1 % of the pane's on the same pixels).

## Pages

A multi-page file is one navigation stop; its pages are `Ctrl+PageUp` / `Ctrl+PageDown` inside it
(`next_page` / `prev_page`). `codec::decode(bytes, ctx, threads, page)` decodes one page and the
raster (then `display_image`, `gpu_image_mac`, `mv_image_info.page_count`) carries `page` and
`page_count`. TIFF pages are the full-resolution IFDs in file order; reduced-resolution subfiles (a
scanner's thumbnail) are skipped. An ICO's pages are its directory entries in the still's rank order
(largest, then deepest: page 0 is the still, then the smaller sizes). A HEIC's pages are its
top-level images (a burst or image collection): page 0 is the primary, then the others in file
order; thumbnails, auxiliary images (alpha, depth, gain maps), a derived image's inputs and the
primary's `altr` alternatives (a `tmap`) are not pages, and an `msf1` sequence stays an animation
(`codec/heif.cpp`, `heic_pages`). A single-image HEIC pays one libheif call for the count. Page 0 is
the file as always — cached, prefetched, thumbnailed. A
page past 0 is one decode at the view generation the turn set: no cache, no prefetch, no first-pixel
preview, published under its own key so the canvas fits it like a new stop. Windows turns pages
through `mv_folder_select_page` (ABI 0.16); the Mac host calls `present_lab_mac::open_item(…, page)`.
The host remembers the count the core last reported and shows "Page n of m" in its notice line.
**Scrolling a document.** Over a PDF or DOCX with the filmstrip hidden, the wheel and trackpad
scroll instead of zooming (`⌘`/`Ctrl`+wheel and a pinch still zoom; with the filmstrip shown the
wheel zooms as on any still, and the "Press T" hint below says so). Both hosts feed each event to
the shared `canvas::document_scroller` (`canvas/document_scroll.h`), which decides pan or page turn
and turns the travel into whole screen pixels. A wheel notch is a tenth of the canvas and goes to
`input_snapshot::scroll_px_x/y`: the render thread moves the camera *target*
(`camera::pan_by_screen`) and the canvas spring (ω=18, ζ=1) glides the view there, so a notch never
jumps. A trackpad's deltas and its momentum go to `scroll_direct_px_x/y`: `camera::scroll_direct`
moves the view with the target, so the page stays under the fingers. The render thread publishes
which vertical edges the camera rests on (`scroll_edges()`, both at fit). Pushing past one turns the
page at once, with no hold: a notch, or any trackpad travel past the edge of a page taller than the
canvas; at fit (the whole page on screen) a trackpad turns one page per third of the canvas height
of travel. The new page keeps its on-screen width and lands at its top (forward) or bottom (back)
(`camera::turn_page`) instead of fitting, and momentum carries on into it, so a fling runs through
the document. Until the render thread acknowledges the turn (`page_land_ack()`, stored after the
edges; 0.5 s timeout for a page that fails) the published edges are the old page's, so nothing turns
again and the vertical travel is dropped. Pages are still separate stops, not one continuous strip:
laying the next page out under the current one needs two pages on the canvas at once, which the
one-still present path does not do. Hosts: `-scrollDocument:` (main_mac.mm), `scroll_document`
(main.cpp, `WM_MOUSEWHEEL` / `WM_MOUSEHWHEEL`; a touchpad is a delta that is not a multiple of 120).

### Page sidebar

Issue #429 ([16](16-commands.md) "Page sidebar" for what the user sees). The thumbnails are small
renders of the document's own pages, `kPageThumbLongEdge` (320) px on the long edge, drawn at that
size rather than resampled from the 3200 px page, and kept in the folder thumbnail cache as rows
keyed `path#page=N` under the file's own stamp (`image::page_thumb_key`, beside clip moments'
`#t=`). They never come from the canvas's decode and never run on the UI or render thread.

- **One open per batch.** `codec::decode_pages` renders a list of pages from one open of the file:
  CoreGraphics / Windows.Data.Pdf open the PDF once; a DOCX or PPTX is read and laid out once and
  only the asked-for pages are drawn. Opening per page would make page 250 of a DOCX cost 250
  layouts. `image::make_page_thumbs` looks every page up in the cache first, then reads and renders
  only the misses and stores each as it lands.
- **The window, not the document.** The sidebar asks for the pages it shows and two either side.
  `image::page_thumb_book` (shared by both hosts) keeps what is landed and in flight and the last
  window; a queued job drops pages that have scrolled more than eight rows out of it before
  rendering, so flinging a 300-page strip renders where it lands, not everything it passed. Nothing
  is rendered up front: opening a document costs what it did before.
- **Stale work.** The book's serial names the document. Another stop starts a new one; a page of
  the last document still rendering is refused when it lands and never reaches the strip.
- **Hosts.** Windows: `mv_folder_page_thumbs` / `MV_COMPLETION_PAGE_THUMB_READY` (ABI 0.32,
  [14](14-abi.md)), drained by the island (`IslandHost.PageSidebar.cs`); native shows it from
  `apply_view_state` (`page_sidebar_shows`) and learns the page count when the island sees
  `IMAGE_OPENED` (`chrome_cmd_image_opened`). Mac: `folder_model::request_page_thumbs`, the lab's
  `page_count_known`, `PageSidebarView.swift`. Both reserve the strip with
  `input_snapshot::chrome_left_px`, so the canvas fits the page right of it, and both keep the
  strip up while arrowing from one document to the next until the new count is known (otherwise
  the canvas would refit twice).
- **A click** turns the page the way `Ctrl+PageDown` does (`turn_page`): one decode of that page.

## Leaving kinds out of a listing

Settings → File types, "Show audio files" and "Show documents", are **off by default**: audio and
documents are Open With types (D5, 2026-10-03), so a camera folder holding a stray PDF or MP3 does
not list it unless asked. Off maps to `io::kHideAudio` / `kHideDocuments` (`io::is_hidden_kind`, by
extension). The scan is unchanged
and kept whole; the filter runs where the listing is applied, so switching a kind back on needs no
rescan. Windows: `apply_folder_list` in the core, set by `mv_folder_set_hidden_kinds` (ABI 0.19).
Mac: `-refreshFolderIfChanged` over the folder model's snapshot. The file a folder was opened on,
and the stop on screen, always stay, so Open With on a hidden kind still shows it. Folder-tile
counts (`folder_summary`) are not filtered.

**View ▸ Show** (issue #206, [16](16-commands.md) "Status, sort, filter, typeahead") narrows the same way and
in the same place: more bits of the same word (`kHideStills`, `kHideClips`, `kHideRaw`,
`kHideUnmarked`), each stop being exactly one of still, RAW, clip, audio or document
(`io::is_hidden_stop`; a RAW+JPEG pair is RAW whichever half leads, a Live Photo is its still).
`io::keeps_stop` is the one rule both hosts apply. Unlike Settings' kinds, the relist a new filter
choice makes does not keep the stop on screen unless it passes, and a filter that leaves nothing
keeps that stop. Windows: `mv_folder_set_kind_filter` (ABI 0.20) beside the Settings word, with the
marked paths for `kHideUnmarked`. Mac: the host's `_kindFilter`; it does not pair, so each half of
a RAW+JPEG is filtered as its own file. A mark on a file the listing hides is kept.
Issue #207 adds the cull bits (`kHideRejected`, `kHideUnpicked`, a label in bits 8–10), which are
not names: each stop's rating and label (`io::cull_marks`, the primary's, sidecar first) is read on
a worker and cached by path + size + mtime ([06](06-metadata.md) "Rating and label for the cull
filter"), and the relist only looks them up. Missing ones are read by one background job that
relists when done; nothing waits for them on the open or the first pixel.

## Not built

- Android / Samsung motion photos (JPEG with an appended MP4) are not detected or played; such
  a JPEG is a plain still (metadata writes route it to a sidecar because of bytes after EOI).
- Live Photo pairing does not check the HEIC/MOV `ContentIdentifier`; it is stem-only.
- Live Photo hover-to-play and "Extract video".
- Voice-memo `.wav` companion playback; the "show hidden" toggle.
- Direction-aware prefetch weighting and a thumbnail-resolution ring beyond ±2.
- Progressive refinement of progressive JPEG / interlaced PNG passes.
- Disk thumbnail as first pixel for a still (used only for clip placeholders).
- An "ignore orientation" toggle.
- Populating from the OS thumbnail cache; BC7 GPU-resident thumbnails; a content-hash key.
- macOS ImageIO path for HEIC.
