# Plan — albums, on this computer, on a paired server, and suggested

Status: **plan, slices 1–3 in progress** (owner's ask, 2026-12-14). The slice issues and draft PRs are listed in §9.
Builds on the timeline core (`src/addons/ai/timeline.h`, #814/#815: `capture_day`, `find_trips`,
`trip_name`), the Driftwire service (`docs/design/28-driftwire.md`, `docs/plans/nas-owner-and-guests.md`)
and the catalogue (`src/catalogue`, `docs/plans/mobile.md` §5).

Owner rules that shape it: everything on-device, no network for analysis; files are never moved or
rewritten to make an album; a new phone feature is demoable in SAMPLE; old apps and servers keep working.

## 0. One collection type, shared (owner, 2026-12-14)

Albums, trips, On this day and the other suggested sets are **one type**, `mv::album::collection`
(`src/album/album.h`). The owner decided this on 2026-12-14, so that the timeline work and albums
build on the same thing. **This work owns the type**, its storage, its sync to the server, guest
scoping, and the keep and dismiss transitions. Timeline buckets (year, month, day) are not
collections.

| Field | Meaning |
|---|---|
| `id` | 32 hex. An owner's album is random. A suggestion's is `suggestion_id(kind, first, last, place, people)`, stable across recomputation (formula in album.h, computable on any platform) |
| `kind` | `album`, `trip`, `on-this-day`, `person`, `place`, `event`, `highlights` |
| `origin` | `owner` or `app` |
| state | `suggested` (offered only, never stored), `kept`, `dismissed` |
| `name` | the title |
| `first`, `last` | yyyymmdd, inclusive (timeline.h's names); 0 for an album |
| `place`, `people` | optional; part of a suggestion's id |
| `cover`, items | an entry, and the ordered references (§1) |
| `pinned`, `rank` | the Collections view: pinned first, then the owner's order, then by name |

**Who produces which kinds**

| Kind | Produced by |
|---|---|
| `album` | the owner |
| `trip`, `on-this-day` | the timeline work (#814, #815, PR #824). It produces them as suggestions through this type and does not store them itself |

**Ids for the timeline's kinds.** One id per suggestion: `suggestion_id`. A trip passes
`first`, `last` and `place` = its median's whole-degree cell (`"38,-10"`, the floor of each), no
people. On this day passes `first` = `last` = that earlier day, place `""`. The trip's name
(`trip_name`) goes in `name`, which is not part of the id, so renaming a place or installing Places
never brings a dismissed trip back.
| `person`, `place`, `event`, `highlights` | Local search's suggestions (§8, slice 3) |

**The transitions.** A suggestion is not stored while it is only offered: its producer recomputes
it at will. `pending()` (ABI: `pending`) drops the ones already answered. Only the owner's answer is
stored:

- **keep**: a kept collection with the suggestion's id, items and cover, an ordinary collection from then on;
- **dismiss**: a dismissed record with the id and no items.

Either way the suggestion is never offered again, on any device: the answer syncs like any other
edit, and the later answer wins. Deleting a kept suggestion does not bring it back either. The
records that stop a suggestion coming back are never erased by `compact`.

**Views.** One Collections view, on desktop and phone, lists albums, trips, people and the other
kept collections together, pinnable and reorderable, with the same slideshow on any of them. Pending
suggestions show beside them with Keep and Dismiss. The timeline work adds its markers and
"Keep as album" on its own screens, calling `keep`. No layout has been decided yet.

The rest of this plan says "album" for any collection.

## 1. What an album is

A named, ordered list of **references**. Adding an item never copies, moves, renames or writes the file,
its sidecar or its metadata. An item can be in many albums. An item whose file has gone shows as
missing, with its name and last known path; it is never dropped silently. Only the owner's Remove
takes it out.

Three kinds of reference (`album::item_ref`, `src/album/album.h`):

| Source | `path` | Also kept |
|---|---|---|
| `file` | absolute path when added | size, capture time (`taken_at`), fingerprint |
| `photos` | the PHAsset local identifier (the viewer's `photos:<id>`) | capture time |
| `server` | `<service root id>/<relative path>` (the desktop's `remote:<server>/<root>/<rel>`) | library id, size, capture time, fingerprint (filled in by the publisher, §3.4) |

**Identity across a rename or move.** The index has no content hash, and a moved file comes back as a
new asset. So an album stores, per file, a **fingerprint**: BLAKE3 over the file's size (8 bytes, LE),
its first 64 KiB and its last 64 KiB (`album/fingerprint.h`, ~0.3 ms a file; reading 128 KiB, never the
whole file). Finding a file again (`album::resolve`):

1. At its recorded path, with the same size and fingerprint: **here**.
2. Else among the files the index knows with the **same size** (an indexed lookup), those with the same
   capture time first, the first whose fingerprint matches (at most 64 hashed): **moved**. The album's
   entry is then repointed to the new path. This computer's albums are never synced, so repointing
   needs no stamp; server entries are never repointed (the server's path is the identity there).
3. Else **missing**.

Without Local search installed step 2 has no candidates, so a move shows as missing until the file is
back or re-added. A Photos item is checked by PhotoKit on the Mac; a server item by the server.

### 1.1 A folder as an album (owner, 2026-12-14)

Any existing folder can become an album, without touching a file. The owner chose to offer both:

- **Make album from folder**: a one-time snapshot. The album gets the folder's media files as they
  are now, in name order (with subfolders when asked), named after the folder. From then on it is an
  ordinary album: reorder, remove, add, cover. Files added to the folder later do not appear.
- **Keep in step with folder**: the album follows the folder. Its items are read from the folder
  each time it is listed or opened, so new files appear and deleted ones go. While it follows, items
  cannot be added, removed or reordered (the folder decides). It can still be renamed, pinned,
  ordered among collections and shown as a slideshow. Its cover is the folder's first file.
- **Stop following** turns it into a snapshot of what the folder holds at that moment.
- **A followed folder that is gone** (an unplugged drive, a renamed folder) shows the items kept
  from before, flagged "folder missing"; nothing is dropped.

Followed folders are this computer's folders for now. A paired server's folder (`remote:`) and
Photos albums can be snapshotted later through the same verb; following them is slice 2 work.
The link is the collection's `folder` and `subfolders` registers, synced like every other field.

## 2. Where albums are kept

- **This computer's albums** (files and Photos items): `albums.json` in the app's data folder (beside
  `settings.ini` / Application Support), written whole through an atomic replace. Not in `index.db`:
  albums are the app's, Local search is an add-on.
- **A paired server's albums**: on the server (§3), cached on each client per library id in
  `albums-<library id>.json` with the client's not-yet-sent edits.
- **The phone**: the cache per paired library, and for SAMPLE a local copy (§7).

A computer's own albums never leave it. Server albums are only those created **in** a server library
(the album sheet's "On <server name>" section), and may hold only that server's items, so a guest
grant to an album can never reach a file on someone's Mac.

## 3. Albums on a paired server

### 3.1 Where they live

On the server, in its state folder beside `serve.json` (not the secrets store, whose values are
capped at 2 KiB; not the share, which anyone on the LAN who can write the share could edit):
`albums.json`, the merged state (§4), plus `albums.rev`, a counter bumped on every change. It is
the authority for live sync.

### 3.2 The wire

A new optional stream op, **`albums`** (`serve_wire.h` op 12, bit `kOpAlbums`, by name in hello/caps).
Request: `{"since":rev, "put":<album state JSON or absent>}`. The server merges `put` (owner and full
devices only; a guest's or read-only device's `put` is refused), saves, and streams back
`{"rev":N,"albums":<state of the albums changed since `since`, as this session may see them>}`.

- A session whose grant is limited sees only its granted albums (§5) and the items in them.
- An older server does not list the op: the client shows the server's albums read-only from the
  catalogue (§3.4), or none, and its sheet says "Update the server to edit albums here".
- An older client never asks: nothing changes for it.
- `kVersion` stays 1, as for every addition since (nas-owner-and-guests.md §4).

Clients pull on connect and every 120 s with the catalogue poll, and push an edit at once (queued while
offline, retried on connect). Desktop and phone use the same `mv::album` merge, so each one's cache is
`merge(cache, server)` and an edit is `merge(server, edit)`.

### 3.3 Who may edit

Owner and unlimited devices edit. A device with a grant (timed, scoped or guest) reads only. Editing is
authorised by the Noise session's device key, the same as `write`/`move` today; the album state itself
carries no signatures.

### 3.3a As built (2026-12-14)

- The server's side is `addons/driftwire/serve_albums.{h,cpp}` (`album_book`): `albums.json` and
  `albums.rev` in the service's data folder, plus a revision per collection (`{"rev":N,"of":{id:rev}}`),
  so `since` returns exactly the collections changed after it, and an edit pushed late after a long
  time offline still reaches everyone. `serve` and `host` give it to the service through
  `server::options::albums` (hooks), so `mv_wire`, which the phone links, carries no album code.
- The answer streams the state as the body (as `list` does) and the revision in the end's `count`;
  the request is capped at 8 KiB, so a client sends its changes as puts of at most 3,500 bytes of JSON
  (`album::put_pieces`), each a whole album or an album's header with some of its entries.
- Who may edit, as built: the owner and devices paired without a grant. A desktop paired with a plain
  code has a "view" grant (owner call 1 of desktop-client.md) and reads only, until its admin lets it
  change.
- The desktop (`album_abi.cpp`): one store per paired server, `albums-<server id>.json` beside this
  computer's; `list` adds every server's albums (each row's `server`, "" for this computer's) and a
  `servers` array saying synced, unreachable, unsupported or read_only; an edit to a server's album
  goes to its store and is pushed at once; the copy is pulled again when listed after 120 s, or on
  `{"do":"sync"}`. A create with `"server"` makes the album there. A server album holds only that
  server's items (O2).
- The phone (`src/mobile/albums_abi.cpp`, `LinkCollections.swift`): `mv_link_albums` carries the op;
  the store's `outbox` verb gives the puts not yet sent and `merge_server` takes the answer and the
  revision (`albums-<library>.rev`). An edit syncs at once, the list pulls every 120 s; the sample keeps
  its albums on the phone.
- Not built yet: §3.4 below (the catalogue copy), `pair-code --albums` on the command line (the
  admin `guest_code` verb takes `albums` already).

### 3.4 Signed with the catalogue

Each catalogue generation the publisher builds carries `albums.json`, the server's merged state as the
publisher last pulled it, named in the manifest's `files` with its SHA-256, so it is covered by the
generation's Ed25519 signature like every other file (`catalog.cpp`). Older phones copy it and ignore it
(sync copies any `files[]` row: no format bump). Uses:

- a phone with no live connection (the nearby copy, or a server without the op) still shows the albums;
- the publisher fills in what phones could not: each server entry's size, capture time and
  fingerprint from its own index (`fill_ref`), pushed back with the next sync.

## 4. Sync and the conflict rule

**The state is a merge of registers** (`album::merge`). Each album has `name`, `cover` and `deleted`;
each entry has `present` and `pos` (its order key). Every register holds a value and a hybrid
logical clock stamp `(wall ms, counter, device)`; merging keeps, per register, the later stamp.
That is commutative, associative and idempotent: devices can sync in any order, as often as they
like, after any time offline, and converge.

**The rule, for two devices editing the same album offline:**

1. **Per field, the later edit wins** (by the stamp: wall clock, made monotonic by the HLC so a device
   whose clock is behind still orders after what it has seen). Rename on the Mac and rename on the
   phone: the later rename. Two cover choices: the later one.
2. **Adds always survive.** Two devices adding photos both keep their photos. The same photo added on
   both is one item (by fingerprint, else path), at the first one's place.
3. **Remove beats an earlier add, an add beats an earlier remove**, per entry, by the same rule.
4. **Reorders**: each moved item's new place is the later move's; items placed between the same two
   neighbours on two devices both stay, ordered by entry id.
5. **Delete is a flag, not an erase.** Deleting an album while another device edits it offline keeps the
   other device's edits inside the deleted album; the album stays deleted (the delete's stamp is still
   the latest on that field) and is listed in **Recently deleted**, where Restore brings it back with
   everything. A deleted album is erased for good after 30 days with no edit (`compact`, run by the
   server and each cache).

Nothing in a merge ever silently loses an item; the worst case is an album both deleted and edited,
which is restorable.

## 5. Guests scoped to an album

`grants::grant` gains `albums` (album ids, optional, like `roots`; `limit.albums` from
`pair-code --albums` and the card). A grant with `albums` and no `roots` sees **no folders**, only
those albums. The service:

- answers `albums` with only the granted albums (present entries only) and refuses `put`;
- allows `stat` / `read_range` of a file in a non-granted root only when `<root id>/<rel>` is a present
  entry of a granted album (`album_scope`, rebuilt when the album state's rev moves, checked by the same
  2 s timer as expiry so a removed item stops being readable within 2 s);
- `list` of a non-granted root stays refused (a guest browses the album, not the folder).

The catalogue gap is the folder grant's gap (nas-owner-and-guests.md §5.4, option A): the guest's
phone holds the whole signed catalogue (thumbnails, places, people) and can see tiles outside its
grant, though never the originals. The phone app shows a scoped guest only its albums. Closing that gap
is per-scope catalogues, still unbuilt, now for albums too. **Owner decision (O1) below.**

Rolling the server back past albums: grants are stored as one list, and an older binary rejects a
list with a key it does not know, so it refuses every limited device until the owner pairs them again
(the same rule `backup` set, grants.h). Unlimited devices keep working.

## 6. Versioning

| Thing | Change | Older reader |
|---|---|---|
| `albums.json` (all copies) | `{"format":1,"collections":[...]}`, new | refuses another format; never guesses |
| Wire | optional `albums` op by name | not offered by an older server; never asked by an older client |
| Catalogue | one more `files[]` row, `albums.json` | copied, ignored |
| Grants | optional `albums` key | as §5: a rollback past albums refuses limited devices |
| ABI | `mv_albums_*` (mediaviewer.h 0.49), `mv_ai_api.assets_of_size_json` and `album_suggestions_json` appended after the timeline's four | struct_size / NULL checks |

## 7. The phone

The Library tab gets **Albums**: the paired server's albums (live), each a grid opened in the normal
viewer; create, rename, delete, add the item on screen or a selection, remove, reorder, cover, when the
server offers the op and this phone is not limited. **SAMPLE**: the sample library has no server, so its
albums are a local store seeded with two albums from the sample's own items; edits work and stay on the
phone. Republishing the sample release is not needed for this (the seed is in the app); it is needed
only if the owner wants the albums inside the signed sample catalogue.

**Built (slice 1, phone).** A Collections tab (`src.ios/.../MobileUI/CollectionsScreen.swift`) over
`CollectionsService` (MobileKit): albums and kept collections, pinned first then the owner's order;
pending suggestions with Keep and Dismiss from any `SuggestionSource` (none on the phone yet but the
sample's; the timeline's trips and On this day plug in as further sources); Recently deleted;
Add to Album from the viewer, from a folder's Select bar and from an album's own Add. The store is
`mv_mobile_albums_call` (`src/mobile/mv_mobile_albums.h`), the desktop's verbs over `mv::album::store`,
one file per library: `Application Support/albums/albums-<library id>.json`, removed by Forget. Items
are named as the desktop names them, `remote:<server>/<root>/<path>` (`mv_link_server_id`,
`mv_asset_place`), and found again in the catalogue on the phone with `mv_asset_find` (in file mode,
in the server's folder); one not found is listed as missing above the album's grid until removed.
The sample's store is seeded on first open (two albums from the sample's items, one with an item that
is not on the server) and the sample offers one suggestion (its busiest day); nothing in the signed
sample changes.

**Covers with the sensitive-content blur on (#833).** The phone picks covers itself, from the album
state it already holds, so the wire and the store's file are unchanged and peers of any age work. The
phone's `list` answer says whether the cover is stored or the first item standing in
(`cover_chosen`, `mv_mobile_albums.h`). When a first item standing in is blurred, `LinkCollections`
takes the first item that is not (`CollectionCover`), the desktop's `album::cover_of` rule: a stored
cover stays, and an album of blurred pictures only keeps its blurred cover. A suggestion's cover is
moved before it is offered, so Keep stores the one shown. Covers are picked again after Show and when
the app leaves the screen. With the blur off no album is read for this.

## 8. Suggested albums (Local search)

Built (slice 3). `src/addons/ai/suggest.{h,cpp}` groups; `engine::album_suggestions_json` runs one
pass at a time on its own thread (never the caller's), from what `index.db`, `faces.db` and the
stored picture vectors already hold, caches the answer and starts a new pass when it is over 15
minutes old. The pack's `album_suggestions_json` row carries it; `mv_albums_call` `suggestions`
leaves out the answered ones. Nothing is created until the owner keeps one; nothing is uploaded; no
file is read.

| Kind | Signal | Thresholds | Identity (hashed, §0) |
|---|---|---|---|
| Trip, On this day | the timeline's (#824), through the same type | as #824 | as #824 |
| Event | a burst: a session (pauses under 90 min) whose densest 6 h holds the photos | ≥ 25 photos; of the located ones ≥ 60 % within 1 km of their median | its day(s), and place = whole-degree cell + `@` first hour (`38,-10@18`; `@09` with no location) |
| Person over time | a named person | ≥ 30 photos over ≥ 90 days | people `name:<lower-case name>`, no dates |
| Group | two named people together | ≥ 15 photos with both | both names, no dates |
| Place visited often | a 0.01° cell (about 1 km), not home | ≥ 4 visits (a visit starts ≥ 7 days after the last photo there), ≥ 20 photos; home = a cell on over 40 % of the located days | place = the cell (`50.82,-0.14`), never the Places name |
| Highlights | the last complete calendar month | ≥ 8 photos (no clips); the best 24 | first and last day of that month |

An identity carries nothing that moves as the library grows: more photos of Anna, a later visit,
Places installed or removed do not make a dismissed suggestion new again.

**Leaving out.** Screenshots, receipts and documents are in no suggestion: the search's own
calibrated answer to the words "screenshot", "receipt" and "document" (its precision default), and
any file whose name says screenshot. Near-duplicates (highlights only): shots within 10 s whose
stored vectors have cosine ≥ 0.95; the better cover score stays.

**Cover**: the item with the best `sharpness × (1 + 0.5 × faces, two at most) × (1 + 0.1 × rating)`.
Sharpness comes from the stored picture vectors, not pixels: the margin between the prompts "a
sharp, in-focus photo" and "a blurry, out of focus photo", squashed to 0..1. (The pixel measure first
planned here, the Laplacian of a tile, would mean decoding files in a pass meant to read nothing.)

**Name and reason**: the most common Places name and the date ("Lisbon, 3 May 2026"; "40 photos in 3
hours at Lisbon"); "Anna over the years", "Anna and Ben", "Brighton" ("5 visits to Brighton since
2026, 30 photos"), "Highlights of November 2026". **Degrading**: without Places, names are dates (an
event) or "A place you return to"; without faces, no person or group suggestions; without the picture
model loaded, sharpness is unknown (0.5) and only files named as screenshots are left out.

**Keep** stores an owner-visible collection with the suggestion's items, name and cover (all may be
edited first; the id does not change); **Dismiss** stores a record with no items. Either way it is
never offered again (§0).

## 9. Slices

| Slice | Issue | PR | What |
|---|---|---|---|
| 1 | manual albums | draft | `src/album` model and store, `mv_albums_*` ABI, Mac and Windows chromes, the phone over SAMPLE |
| 2 | server albums | draft | `albums` op, server store, grant `albums`, catalogue copy, client sync |
| 3 | suggestions | draft | `album_suggest.h` grouping, engine and `mv_ai_api`, the chromes' Suggested section |

## 10. Owner decisions

- **O1 (default taken: option A).** An album-scoped guest's phone holds the whole signed catalogue, as a
  folder-scoped guest's does today. Per-scope catalogues would close it for both; that is its own slice.
- **O2 (default taken).** Server albums hold only that server's items; a mixed album (Mac files plus
  NAS files) is not offered, so nothing on a Mac is ever reachable by a guest.
- **O3 (default taken).** Deleted albums are kept 30 days in Recently deleted, then erased.
