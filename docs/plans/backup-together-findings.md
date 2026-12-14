# Mac + iPhone backing up at once: what actually happens (2026-12-14, before any fix)

Harness: `tests/test_backup_together.cpp` (then a hidden `[.backup-together-before]` case; now
`[backup-together]`, in `mv_mobile_link_tests`):
a real `driftwire serve` on loopback with one backup folder, two paired devices ("iPhone",
"MacBook"), one iCloud library of 60 photos / 80 files (photos, Live Photos, clips), every file
only in iCloud (each download waits 6 ms), the phone engine (`src/mobile/backup.cpp`) and the Mac
engine (`src/shell/photos_backup.cpp`, server folder) started together.

| Case | Files in folder | Extra copies | Bytes sent / library | iCloud downloads | Overwrites | Copies dated by upload day |
|---|---|---|---|---|---|---|
| Same layout (both year/month), at once | 80 | 0 | 126–150 % | 80 phone + 80 Mac | 0 | 0 |
| Each app's default layout (Mac year/day, phone year/month), at once | **160** | **80** | **201 %** | 80 + 80 | 0 | **80** |
| Phone finished, then the Mac's first run | 80 | 0 | 0 % from the Mac | Mac fetched all 80 again | 0 | 0 |

- **Nothing overwrites anything.** The service never replaces a file (`rename_no_replace`); a
  second identical file is answered "existing". The owner's suspicion of overwriting is wrong.
- **But half the work is wasted, as the owner felt.** Both engines list newest-first and both
  fetch every original from iCloud, hash it and offer it. Two devices on the same photo at the
  same moment both upload all of its bytes (each its own `.mvpart`); the second commit is then
  thrown away as "existing". 26–50 % extra upload, 100 % extra iCloud download and hashing.
- **With each app's default layout every photo is stored twice.** The Mac defaults to
  `YYYY/YYYY-MM-DD`, the phone to `YYYY/MM`; the service's "already there" check looks in one
  folder only, so the two trees never meet.
- **The Mac's copies on a server carry no date.** `server_folder::put` sends no `taken`; a copy
  the Mac delivers is dated the day of the upload. In the same-layout case the phone's later
  offer of the same bytes stamps it (that is the "restamps" seen: one-way, never back and
  forth). In the default-layout case all 80 Mac copies stay dated by the upload.
- No ledger/manifest fight: the phone's ledger and the Mac's manifest are separate files; the
  phone's ledger copy on the server is only its own.
- No "name (2)" duplicates: identical bytes are recognised, and both devices fetch the same
  original bytes from Photos.

## After the fix (2026-12-14: the `claims` op, the Mac sending `taken`)

Same harness, same library, both at once (`[backup-together]`, 5 runs in a row green):

| Case | Files in folder | Extra copies | Bytes sent / library | iCloud downloads | Overwrites | Time changes per file | Undated |
|---|---|---|---|---|---|---|---|
| Same layout, at once | 80 | 0 | ~101 % | 80 in all (e.g. phone 51, Mac 29) | 0 | ≤ 1 | 0 |
| Each app's default layout, at once | 80 | 0 | ~101 % | 80 in all | 0 | ≤ 1 | 0 |
| Phone finished, then the Mac | 80 | 0 | 0 | Mac 0 | 0 | 0 | 0 |
| Mac finished, then the phone | 80 | 0 | 0 (its ledger copy only) | phone 0 | 0 | 0 | 0 |

The second run of each device after a joint run fetches, sends, overwrites and restamps nothing.
A volume that refuses file times: both reports count the undated copies, and the first run after
it takes times again dates them all without sending anything.
