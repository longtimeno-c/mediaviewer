# 26 — The Photos library as a folder, and its backup (macOS)

**Status: built 2026-10-03 on the branch `claude/macos-icloud-photos-improvements`, owner request
of 2026-10-03 ("can we have it as a folder that is opened? instead of just searching? (only if it
has been added in settings)"; "a tool … to export them to a nas … backup all my icloud photos to a
local directory"). Mac-only under D9, like the source it extends (docs/design/17 "Photos library
source", issue #72). The Windows half is nothing by design: iCloud for Windows syncs to a folder,
which a folder root already is.**

Three things live here. The first two are the owner's Photos asks; the third was found while
doing them and is a viewer fix on both platforms.

1. **The library as a folder.** Once the user has added the Photos library in Settings (Local
   search → *Add Photos Library*), it is one more place to open: a **Photos Library** row at the
   top of the folder tree (`⌘⇧E`), an **iCloud Photos** row with a cloud at the top of
   **File → Open Recent** / the Dock menu (owner, 2026-10-05; it has no remove button and
   follows Settings when the window is key again), **File → Open Photos Library**, and
   `mv_chrome_open_photos_library` for the chrome. It opens as a listing titled *Photos
   Library* — the gallery, filmstrip, keys and marks of any folder — oldest first (the Photos
   app's Library order), the newest selected. Opening says *Opening the Photos library…* at
   once, keeps it up until the listing ends, and ignores another click while the listing runs;
   the listing takes each name from the fetched asset — PhotoKit's private `originalFilename`,
   its property set (`PHAssetPropertySetOriginalMetadata`) fetched with the assets in one query
   — and falls back to the original's resource only when that is missing. Names are cached by
   asset and modification date. It costs about what the AI pack's walk does (23 k assets:
   +~90 ms over the bare walk), not one resource lookup per asset (that took 15 minutes on
   24 k assets, #420). The name is the file as shot (`IMG_0001.HEIC`) for an edited item too;
   the resource lookup used to name 8,462 of 23,277 edited items `FullSizeRender.*`. The time is in the unified log,
   `photos: listed N assets in M ms` (count and time only). Not before the library was added:
   the row, the menu item and the backup section are absent until then, and absent again after *Remove*.
   The welcome card also shows an **iCloud Photos** row, on its own above *Recent folders*.
   It opens Settings at *Photos Library* (the backup), not the listing (owner, 2026-10-05):
   from the empty window, the library's settings are what the row is for.
2. **Backup.** Settings → *Photos Library* → **Back Up Now**: every original of the library,
   copied and verified into a folder of the user's choosing (a NAS share, a drive), in the
   folders the user picks — Import's `YYYY/YYYY-MM-DD/<original name>` unless changed (issue
   #414). Run again, it copies only what is new or missing.
3. **Clips play the right way up.** A portrait phone clip is coded landscape with a 90° display
   matrix in its container. The player ignored it, so every such clip — from Photos or from a
   card — played sideways, and its poster tile was sideways too. Both read the matrix now.

## Virtual items (the folder)

A Photos asset has no path, and a 23 k-asset library cannot be turned into 23 k files to list
it (docs/design/17 measured 7 ms a resolve, and most originals are only in iCloud). So the folder
model gains **virtual entries**: a `list_entry` whose `is_virtual` is set is listed as given —
name, stamp and size from the provider, no stat — under the pack's own key, `photos:<id>`
(`shell/folder_model_mac.h`). Everything the host does with a listing (gallery, filmstrip, marks,
sort-free list order, duplicate names) works on it unchanged; three things learn the key:

- **Tiles.** `folder_model::set_virtual_items(prefix, thumb_fn)`: a tile for a `photos:` key comes
  from PhotoKit's own cached rendition, network off, and is stored in the thumbnail cache under
  `(key, modificationDate, pixel count)` like a file's. The pack's moment rows for a clip are
  looked up under the same key first.
- **Opening.** The host resolves a key to a file on a worker as it is about to be shown
  (`shell/photos_items_mac.h` `resolve`): the current rendition where Photos keeps it, in place
  and read-only; or, when only iCloud has the original, a `<name> (preview).jpg` written once
  to `~/Library/Caches/MediaViewer/Photos Library/`. The result is memoised, so a second visit is
  as direct as a file's, and the ±2 neighbours resolve in the same job so the next arrow does not
  wait. After 400 ms on a preview the original is fetched from iCloud (the one network request;
  the user's own viewing, owner 2026-09-28) and replaces it in place — the viewer's usual
  first-picture-then-full-resolution refinement, over the network. Navigating away cancels the
  fetch and removes its part file.
- **Writes.** `shell/write_guard.h` protects the key itself and everything under the cache
  folder: Move, Trash, ratings, every metadata edit and trims are refused with the
  docs/design/17 notice; rotate / flip stay edits (never written into the library). **Copy To**
  and drag-out copy the original, fetched from iCloud for it if this Mac does not hold it (the
  user asked for the file). A saved edit is a new photo in the library: see below.

## Edits of a library photo (owner 2026-11-04; docs/plans/edit-refresh.md S0)

Save copy, Enhance (Detail, Restyle, Remove, Extend), Open closed eyes and Improve faces work on a
library item, and what they make goes **into the library as a new photo**; nothing already there
changes (rule 5). One sink, `abi/addon_media.h`, which the Mac host feeds through two hooks set at
launch (`set_photos_hooks`):

- **resolve(key, ctx)** gives the file to read: the current rendition in place, or the original
  fetched from iCloud into the cache folder. Every writer reads through it (`readable_path`):
  `full_still` (Enhance's `open_still`, so Detail, Restyle, Remove and Extend), the faces jobs
  (target and donors) and Save copy (`save_copy_to_library`).
- **add(file, source)** hands a file staged in `staging_dir()` (`$TMPDIR/MediaViewer Saves/`, never
  beside a library file) to PhotoKit (`creationRequestForAssetFromImageAtFileURL`) and returns the
  new asset's key, `"photos:" + placeholderForCreatedAsset.localIdentifier`. `add_to_library`
  removes the staged file whatever the outcome, so the staging folder is empty afterwards.

**Where the result goes.** The add hook tells the host (`-photosAdded:source:`): when the list on
screen holds the source, the new photo is listed right after it (`folder_model::insert_virtual`,
named and stamped by one PhotoKit `describe`), so → reaches it, and the notice says *Added to your
Photos library, next to this photo*. Otherwise the notice is *Added to your Photos library as a
new photo*. The Enhance sheet says the same instead of a file name, the faces notes say
*added to your Photos library*, and a key is never shown (rule 6). The Edit pane's result row
(docs/plans/edit-refresh.md S5) is to select the new key in that listing; until it lands, the notice and the arrow are how to reach it.

**Permission.** Adding needs read-write access (full or limited) or add-only access
(`photos::can_add`). A library item is only listed with read access, so this holds in practice;
when neither was ever asked, Save copy asks for add-only access on the click
(`NSPhotoLibraryAddUsageDescription`). A refusal is a notice, never a silent failure; Enhance's
sheet says how to allow it.

**iCloud-only originals.** The fetch reports progress (`PHAssetResourceRequestOptions.progressHandler`)
to the notice, *Downloading from iCloud… 40 %*, for the viewer's own refinement and for a
writer's read alike, and clears it when the fetch ends. A job's cancel stops a writer's fetch at
its next progress report when the writer passes its `job_context` to the hook (Open closed eyes,
Improve faces, Save copy); Enhance's reads go through `full_still`, whose host-table row carries no
context, so its Cancel does not stop the download yet. Navigating away stops the viewer's fetch.
Two fetches of one original never write at once: the second waits for the first's file (a writer
waiting behind the viewer's fetch cannot be cancelled until that fetch ends). The Edit pane's sliders wait for the
original as they wait for a RAW's develop (*Preparing…*): a preview never becomes the working
image; when the fetch fails the pane says it could not be prepared and the notice says the
picture is a preview.

**Windows** has no library. A OneDrive or iCloud-for-Windows placeholder
(`FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS`, `io::file_stat::cloud_placeholder`) is hydrated by the
worker's read for Save copy and the working image, the status line saying *Downloading this file
from the cloud…* meanwhile; the result is written beside the original and the sync client uploads
it. The Mac shows the same notice for an evicted iCloud Drive file (`SF_DATALESS`).

Tests: `mv_ai_tests "[photos]"`, whose writer audit (`[audit]`) runs every writer above on a
`photos:` key with fake hooks and checks that each calls add exactly once, from the source's key,
with its file staged outside the library, that nothing is written beside the source (bytes and
stamp unchanged) and that the staging folder is left empty; and `mv_tests "[photos]"` (Save copy
into another folder writes nothing beside the source; a new photo is listed right after its
source, never twice).

**Search results use the same path.** The AI chrome used to resolve every Photos result into a
file before opening the list ("Getting N items from your Photos library…", previews written
for the whole result set, its own on-view download). It now passes the keys and the host lists
them as virtual entries (one PhotoKit fetch for the lot gives names and stamps; a deleted asset
drops out). The pack's `itemChanged:` path is the key, so scrub markers, N / Shift+N and Find
Similar ask about the asset with no mapping table. `PhotosLibrary.swift` keeps only tiles,
access and the **added flag**: `mv.photosLibrary.added` (NSUserDefaults, one process), set
while the library is a root of the index and cleared with *Remove*; the host's `available()`
is that flag and PhotoKit access, both.

**Result order.** A Photos search keeps the order the search panel handed it: best match when
the search can answer, else newest by date created (`creationDate`, never the edit time) first
(issue #412, docs/design/17 "Order"). The grid and the gallery and filmstrip opened from it are
the same sequence, and the item opened stays current. Opening the library as a folder is not a
search: oldest first, the newest selected.

**Cleared after.** On-view downloads go when the list ends (a folder opens, another list opens,
Back) and at quit; the whole cache folder is emptied at launch. Previews are small and stay
for the session.

**Show in Photos.** `⌘E` on a library item (a search result or the library opened as a folder)
— **Open in Photos** in the Open flyout, `?` and Settings while such an item is current (issue
#412; *Show in Finder* for a file) — opens it in the Photos app, selected, instead of revealing its rendition inside the library
bundle or the cache folder in Finder (owner, 2026-10-05). Photos has no API for this; its
scripting `spotlight` command does it, sent as an Apple Event built from the key's
`localIdentifier` (Photos' scripting id for a media item), never as script source
(`photos::show_in_photos`). Photos is launched and brought forward first, then the event goes
from a private queue; the main thread never waits on it. macOS asks once whether MediaViewer may
control Photos (`NSAppleEventsUsageDescription`; the hardened runtime needs
`com.apple.security.automation.apple-events`). Refused, or an asset Photos does not show (the
Hidden album), Photos still comes forward, without the selection. Opening a result stays in the
viewer; only `⌘E` changes.

**Not done:** the list does not follow the library live (an import in Photos shows after the
folder is reopened; the index rescans on its own); Share and Copy Path act
on the resolved file only when there is one; a Live Photo's video is not shown beside its
still.

## Backup

`shell/photos_backup.h` is the portable engine, over a `source` (PhotoKit in
`photos_backup_mac.mm`; a fake in `tests/test_photos_backup.cpp`) and `io::verified_copy`
(hashed while read, read back from the destination uncached, compared — docs/design/18's rule, and
the deep network path once docs/design/24's PR 49 lands, since the copy goes through the same call).

- **What:** every asset's **originals** — the photo or video as shot, a Live Photo's paired
  video, a RAW+JPEG pair's RAW — the Hidden album left out, as the phone's backup does (owner,
  2026-12-01: the two backups the same; it was included before).
  Not Photos' edited renditions (edits are non-destructive; the original is what a backup
  keeps), not albums or metadata Photos holds outside the file.
- **Order:** newest first by date created, as the phone's backup (`src/mobile/backup.h`), so
  recent photos are safe soonest and a run stopped part-way has covered the same end on both.
- **Its time:** a copy in a folder carries the asset's creation date as its modified time
  (`io::set_file_times`; on the Mac that moves the created time back too), so Finder, search and
  the phone date a file with no date of its own (a screenshot, a clip without one) by when it was
  taken, not when it was copied. Copies made before 2026-12-01 take it on the next run that finds
  them in place (owner, 2026-12-01: a photo taken days before showed as taken that day). A copy
  sent to a server has the time the server gives it.
- **What the file lacks:** a copy in a folder also gets the place and the date taken Photos knows
  (`PHAsset.location`, `creationDate`) when the file has none of its own, written into the file by
  the metadata writer (`shell/photos_backup_complete.cpp` over `meta/write.h`), a plain JPEG only,
  in place, losslessly and checked; the manifest takes its new size and hash so the next run does
  not copy it again. Never a sidecar of our own (owner, 2026-12-01: "we shouldn't be writing our
  own .xmp"): a HEIC, PNG or clip keeps the tags it came with. A value the file has is never
  replaced. Copies already there get it on the same once-only pass as their time.
- **Where:** Settings → *Photos Library* → *Folders* (`backup::layout`, remembered as
  `mv.photosBackup.layout` beside the destination; issue #414), from the asset's creation date in
  local time:

  | Layout | A file lands in |
  |---|---|
  | Year | `<destination>/YYYY/<original name>` (Import has no such layout) |
  | Year and day (default) | `<destination>/YYYY/YYYY-MM-DD/<original name>` |
  | Year and month | `<destination>/YYYY/MM/<original name>` |
  | Year, month and day | `<destination>/YYYY/MM/DD/<original name>` |
  | Day | `<destination>/YYYY-MM-DD/<original name>` |
  | Flat | `<destination>/<original name>` |

  A second asset with the same name in the same folder gets ` (2)` (`io/collision_name.h`).
  Nothing is overwritten. A layout change moves nothing: a file already verified stays where the
  manifest says, and only a new or missing file is written in the layout chosen now.
- **Resumable, idempotent:** `<destination>/.mediaviewer-photos-backup/manifest.sqlite` records
  every file copied and verified, by its place under the destination at whatever depth its
  layout gave it (`2024/2024-05-17/name`, `2024/name`, `name`), not its absolute path, so a share
  that remounts elsewhere (`/Volumes/photos-1`) or a drive whose letter moved is still the same
  backup (rows from before 2026-10-05 held absolute paths, all in the year/day layout; their last
  three components rebase the same way). The next run skips a recorded file that is still there (one
  stat), holds one the user deleted (below), and a cancelled run picks up where it stopped.
  Zero bytes are written for an asset already backed up. `last-run.txt` beside it lists what
  did not make it. If the destination itself disappears mid-run (the NAS drops off the
  network, the drive is unplugged), the run stops as failed rather than failing — and
  possibly downloading from iCloud — every remaining file.
  A file that fails while the destination still answers (an iCloud download that timed out,
  a send the server dropped) is tried once more after every other file, in the same run; the
  card says "Trying failed files again" meanwhile. Only a file that fails twice is counted as
  failed and listed, and it never reaches the manifest, so the next run tries it again.
- **An edited photo's original:** the editing input's full-size image is the original only
  while a photo has no edits; for an edited one PhotoKit hands back the render. Such a photo
  (a full-size render or adjustment data among its resources) is streamed from its original
  resource instead.
- **iCloud-only originals are downloaded for this** — owner call, this is the user asking for a
  copy of them — into `~/Library/Caches/MediaViewer/Photos Backup/`, copied verified, removed.
  The index's rule (never download) and the viewer's (only on view) are unchanged.
- **Fetched ahead (owner, 2026-12-07: about 2 MB/s to the server with one file at a time).**
  While one file is hashed and sent (or copied), up to three of the next new files (no manifest
  row) are looked up in the library and, when only in iCloud, fetched into the scratch folder at
  once (`options::fetch_ahead`, `prefetcher` in `photos_backup.cpp`), so iCloud's per-file wait
  and the download overlap the send. Files fetched ahead take up to 2 GB of scratch (PhotoKit's size
  hint), beside the file being sent and the next one the run needs, which is always fetched,
  however large. The retry pass is not fetched ahead (a failed file still waits for every other). A file with a row (already backed
  up, or held) is never fetched ahead. Cancel, or a destination that goes, stops every fetch in
  flight and removes what they fetched. Still one send at a time.
- **One run at a time,** on its own thread; it survives Settings closing; quit cancels it between
  buffers and leaves no part file. Progress (counts, bytes, the file being copied) is polled by
  Settings at 2 Hz; the last run is remembered.

- **Photos already in the library (Check library, 2026-11-14; [18](18-import.md#check-library-2026-11-14)).**
  With Import installed, Back Up Now first checks the folder against the Photos library: the folder
  is walked, and a library file is hashed only when its size is one a Photos original has (the size
  comes from PhotoKit without a download), into Import's index, so later runs are a walk and
  lookups. An asset whose bytes are already anywhere in the folder (or, with *Skip photos already
  in → Every library Import knows*, in any library Import knows) is **not copied**: the manifest
  records it as `found`, with where, and the next run confirms it by content, so a file moved or
  renamed inside the library stays found. A manifest file no longer where it was put but whose
  bytes are elsewhere in the library is found, not copied again. A new copy joins Import's index.
  Without Import the backup is as before, and Settings says Import is needed.
  **Check library** (the button beside the scope) runs the same comparison and changes nothing:
  how many originals are already in the folder (and where, for the ones under another name or
  folder), how many would be copied and their size, how many iCloud-only originals have a size the
  folder has (never downloaded to answer; settled when backed up), the manifest's files no longer
  where they were backed up (deleted, or moved and where to), and the duplicates the folder already
  holds. It creates nothing in the destination.
  **Removed from the folder (owner, 2026-12-01, as the phone's backup; it was held from 2026-11-14):**
  a file backed up and then removed from the folder (and not found elsewhere in it) is **copied
  back** by the next run. Bytes someone chose **Leave deleted** for before then (their hash in the
  manifest's `left_deleted`) still stay out, whatever asset or name they come back as. The choice is
  written by `backup::decide_deleted` off the main thread. A file counts as removed only when the
  destination answers with its manifest; one found in another library, only when its own folder
  answers, and only when nothing is there (a stat that is refused or fails holds nothing). Works
  without Import too (without Import a moved file cannot be told from a deleted one). An asset whose
  bytes are left deleted is recorded with an empty place, so it is not fetched from iCloud again
  each run. A MediaViewer older than this, backing up into the same folder from another Mac, does
  not know `left_deleted` and copies those photos back.

### Backup to a server

The destination can also be a shared folder on a self-hosted server this Mac is paired with
(File → Connect to a Server…; [desktop-client](../plans/desktop-client.md) §6), so the library is
backed up to the hosting computer from another one with no share mounted. Settings → *Photos
Library* → *Change…* lists each paired server's shared folders under *On a server*; one this Mac
may only view is listed disabled (the host's owner gives the device the `change` role).
Choosing one opens a sheet (`ServerFolderSheet.swift`): back up to that folder, or open and pick a
folder inside it, or make one with *New Folder…* (`mv_chrome_make_folder`, the service's `mkdir`).
A family sharing one server gives each person a folder this way, as the phone's backup does
([mobile](../plans/mobile.md) §10b "A folder each"); each folder has its own manifest, so another
person's folder is backed up afresh.

- The destination is then the folder's key (`remote:<server>/<folder>/`), kept in
  `mv.photosBackup.destination` like a path. `backup::options::server` is a
  `backup::server_folder` (`shell/photos_backup_server.h`, over `remote::library`): the originals
  are **sent** with the service's `write` op (resumable; the service checks the bytes against
  their hash before a file takes its name; a taken name gets ` (2)`, nothing is replaced), into
  the same layout folders, made with `mkdir` as needed.
- **The manifest stays on this Mac**: `~/Library/Application Support/MediaViewer/Photos Backup
  Servers/<hash of the key>/.mediaviewer-photos-backup/`, with `last-run.txt`. Nothing but the
  photos is written to the server. Another device backing up the same iCloud library into the
  same folder (the iPhone, a second Mac) keeps its own manifest or ledger, and the two share the
  work through the server (below, "The Mac and the iPhone at once").
- **Dated when taken (issue #817):** each send carries the asset's creation date, and the server
  sets the copy's file time to it, as for the phone's. Before 2026-12-14 the Mac sent none, so
  its copies on a server were dated the day they were uploaded.
- **Date and place in the file (issue #817, owner 2026-12-14):** a plain JPEG without its own date
  or place gets Photos' in its tags before it is sent, as a copy into a folder does
  (`complete_from_library`), on a copy in the scratch folder: a file Photos keeps on this Mac is
  copied there first, so the library is never written. The iPhone does the same with ImageIO
  (docs/plans/mobile.md §10b.1).
- A later run asks the server once per recorded file whether it is still there. Gone: sent
  again, as a file deleted from a folder is copied back. "Not there" is believed only from a folder that answers at that
  moment: a refused stat is never a deletion, and a server that drops away (or whose drive is
  unplugged, which reads as not found) or access taken back stops the run as failed, at the first
  such answer; the next run goes on. Cancel stops a send in flight (`server_folder::stop`).
- **Not there for a server:** Check library, *Skip photos already in* and the Review of held files
  (Import's index knows folders on this machine, and a server's folder is not read back); a file
  is hashed once by the backup and once more by the upload.

### The Mac and the iPhone at once (issue #818, 2026-12-14)

A Mac and an iPhone signed in to one iCloud library, backing up into one server folder, used to
each fetch every original from iCloud, hash it and offer it: nothing was overwritten (the service
never replaces a file), but at the same moment both uploaded the same photos, and with each app's
default layout (Mac `YYYY/YYYY-MM-DD`, phone `YYYY/MM`) every photo was stored twice
(`docs/plans/backup-together-findings.md` has the measurements). Now the service is where they
meet (`wire/serve_who_has.h`, the `claims` op, `serve::kClaimsOp`):

- **Same photo on both:** iCloud's id for the asset (`PHCloudIdentifier`, the phone's ledger key;
  the Mac asks Photos for it with `cloudIdentifierMappings`, only for files not backed up yet)
  and the file's original name.
- **Before fetching**, each asks the service about the next few files (8 photos ahead, at most 32
  files a question): *mine* (fetch it; nobody else will for 5 minutes, renewed while its bytes
  arrive), *done* (another device delivered it, and it is still there with those bytes: record it
  in the manifest or ledger where it is, fetch nothing, even in another layout's folder), or
  *busy* (another device has it now: put after every other file, asked again then; still busy
  then, it is left for the next run). A fetch that fails gives the claim up at the next question.
- **The register** of deliveries is the server's own file,
  `<backup folder>/.mediaviewer-phone-backup/delivered.jsonl`, one line per delivery (asset, name,
  place, size, hash, device). A delivered copy deleted from the folder, or changed, is no longer
  *done*: copied back, as both backups promise.
- **Reports** say what the other covered: the Mac's summary "N already backed up by iPhone",
  "N being backed up by iPhone"; the phone's last run the same with the Mac's name.
- **Dates:** a copy whose time the server could not set (a volume that refuses it) is counted;
  the server tries again at every question and every delivery into that folder, and both reports
  say "N copies on the server could not take the date the photo was taken; it tries again next
  time". Every run asks once at its start, so a run with nothing new still dates them.
- **The parity rules hold:** hidden items stay out (neither lists them), a copy deleted from the
  backup is copied back (the register checks the file), and a photo deleted from Photos goes to
  the folder's trash (each device's own deletion history, its own copies and the ones it recorded).
- **An older service, or a folder on this Mac:** no `claims`; each backs up alone, as before.

Measured with two clients against a loopback server (`tests/test_backup_together.cpp`, 60 photos,
80 files, run at once): one copy of each file, 0 overwrites, each file's time set at most once,
bytes sent about 1.01 x the library, iCloud downloads 80 in all (was 160), with either layout.

**Windows** has no Photos library to back up: OneDrive and iCloud for Windows keep photos as
ordinary folders of placeholders. Dropping such a folder onto a server's folder
([16](16-commands.md#folder-navigation)) uploads it, each placeholder downloaded by the read.

**Deleted from Photos (owner, 2026-12-01, as the phone's backup):** Photos' own deletion history
(`fetchPersistentChanges` since a saved token, `photos::pending_deletions`; never "missing from the
listing", so a hidden photo or one outside a limited selection is not a deletion; limited access
starts the history again) names the assets deleted since the last run. After a whole run their
copies move to `<destination>/.mediaviewer-trash/YYYY-MM-DD/<place>` (a server's folder: its own
trash), where the server's trash also puts them; a copy another photo still uses stays, a photo
back in Photos (Recently Deleted) keeps its copy, a found file (the person's own, elsewhere) is
never moved, and more than `kMaxDeletedAtOnce` (100) at once is not a person deleting photos
(iCloud Photos turned off, a library reset): those copies all stay. **Clear out's journal**
(#832 S4): what Clear out deletes on purpose is noted before PhotoKit is asked
(`photos::note_deliberate`, the AI pack's `photos_journal` through the host's
`note_deleted_photos`; kept 60 days or until handled), and those copies move however many
there are; the limit counts only the others. The phone's backup does the same
(`mobile::backup::engine::set_deliberate`); a photo recovered from Recently Deleted is in
Photos again, and the next run sends it again as for any photo missing from the destination.

**Automatic (owner, 2026-12-01, as the phone's backup):** with a folder chosen and *Back up by itself
when Photos changes* on (the default), a run starts when Photos has changed and been quiet a minute
(`watch_photos`), and once two minutes after launch, while the Mac is on mains power.

**Not done:** moving an existing backup into a newly chosen layout; without Import, hashing an existing destination file against the source when the
manifest was lost (such a run copies beside it as ` (2)`); Photos' edited renditions as an option.

## Clips with a display matrix (both platforms)

`video_stream_info::rotation` (0 / 90 / 180 / 270, clockwise) comes from the stream's
`AV_PKT_DATA_DISPLAYMATRIX` (`player::stream_rotation_degrees`, the convention
`edit/clip_common.cpp` already used); every `video_frame` carries it as quarter turns. The
video blitters (HLSL and its MSL twin) take the turn: the camera frames the *displayed* picture
(coded height × width for 90 / 270) and the shader maps back to the coded frame before sampling
the visible rect. Both hosts size the picture after the turn (`picture_size`, `media_width`),
including the Mac's fit on a clip's first frame (until 2026-10-05 it fitted the coded size, so an
iPhone portrait clip sat pinned left and ran off the bottom).
`player::poster_frame` turns the tile the same way, so the thumbnail spec moves
`jpg512.2 → jpg512.3` and old posters regenerate on view (docs/design/04). Tests:
`tests/test_poster.cpp` on the synthetic fixture's 0°, 90° and 180° clips.

## Verify

- `mv_tests "[poster]"`, `"[write_guard]"`, `"[photos_backup]"`, `"[folder][photos]"` pass on
  the Mac; the first three are in the Windows suite too (the engine is portable; PhotoKit is
  the Mac host's).
- In a Mac build: a 640×360 clip with a 90° matrix shows 360×640, upright, with the fixture's
  flat half on the left; with the library added, the tree shows **Photos Library**, opening it
  lists the library in the gallery, an iCloud-only item opens as a preview and becomes the
  original after a moment, Move / Trash / metadata edits are refused, Copy To copies the original;
  Save copy, Detail and Open eyes on an iCloud-only photo each add one asset (the source asset's
  modification date unchanged, the staging folder empty), the progress notice shows while the
  original comes, and the new photo is listed next to its source;
  Settings → Photos Library backs up to a chosen folder, a second run writes nothing; the Mac
  PR 1 present-loop gate still holds.

## Owner calls recorded here (docs/design/12, 2026-10-03)

The library opens as a folder once added in Settings; the backup downloads iCloud-only
originals on the user's own run; the thumbnail spec bump for turned posters.
