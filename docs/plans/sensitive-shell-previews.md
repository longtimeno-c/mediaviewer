# Sensitive content in Explorer, Finder and share previews (#833 S6 spike)

Status: built, 2026-12-22. The owner chose **A** (Windows and Mac). How it works now is in
[design/17](../design/17-local-ai-search.md) ("Explorer and Finder"). Two changes from the
recommendation below: the key is BLAKE3-256 (`io/content_hash`, already in both handlers) rather
than SHA-256, and the Mac group is added at signing (`macpack.py`), since the team is CI's secret.

## The question

Inside the app, a picture Local search flags shows blurred until Show (#833 S1–S5). Outside the
app the same picture still shows as itself in three places:

- Explorer's thumbnail (`src/shellext/thumb_provider_win.cpp`, MediaViewer ProgIds only);
- Finder's Quick Look thumbnail (`src/shell/quicklook_mac.mm`, `MediaViewerThumbnails.appex`);
- the share sheets, which reuse those thumbnails.

The owner asked for a way that is safe (decision 7). Safe means:

- nothing outside the app learns which files are flagged;
- no network;
- no file of the user's is changed;
- no handler of another vendor is replaced.

## What each handler knows

| Handler | Runs in | Knows the path? | Can read app data? |
|---|---|---|---|
| Explorer (`IInitializeWithStream`) | dllhost surrogate | **No**: only a stream | Yes, under the user's profile |
| Quick Look thumbnail extension | its own sandbox | Yes (`request.fileURL`) | Only an app-group container |

Neither handler can ask the AI pack. The pack lives in the app's process and its `index.db` sits
outside the extension's sandbox. Whatever a handler checks has to be a small file the app writes
for it.

## Recommendation

1. **A key file, not a list of names.**
   - While the setting is on, the app writes `sensitive.keys`, rewritten on each
     `MV_ADDON_EVENT_AI_SENSITIVE`. It holds salted SHA-256 keys and nothing else: no names, no
     scores.
   - The salt is 32 random bytes per install, kept beside the file. Without the salt, a key says
     nothing. With it, a key confirms only a file the reader already has.
   - With the setting off, the file is deleted.
   - Windows: `%LOCALAPPDATA%\MediaViewer\sensitive.keys`.
   - Mac: the app group container that the thumbnail extension and the app share. This needs one
     new entitlement on both.
2. **The key.**
   - Mac: (device, inode, mtime, size), since the extension has the path.
   - Windows: the handler has only a stream, so the key is (size, SHA-256 of the first 64 KiB
     and the last 64 KiB). That is two reads the handler already makes for a clip's head. A file
     rewritten in place gets a new key, as a rotation should.
3. **The handler blurs on a match.**
   - It makes its thumbnail as today, then runs `image::blur_sensitive`, the app's own blur
     (`src/image/sensitive_blur.h`).
   - No match, a missing or damaged file, or a stale salt: the thumbnail is made as today.
4. **Share previews** follow on their own, since both sheets ask the same handlers.

## What it cannot do

- **Caches.** Windows' thumbcache and Quick Look's cache keep a thumbnail made before the file was
  flagged. Neither offers a public per-file purge:
  - Windows has `IThumbnailCache`, but no per-item delete. Disk Cleanup clears everything.
  - On the Mac, `qlmanage -r cache` resets everything.

  The app must never touch the file to force a refresh. So a picture flagged after Explorer or
  Finder has cached it stays as itself there until the system evicts it. The honest copy for
  Settings: "Explorer and Finder may keep a picture they had already shown."
- **Other handlers.** A file type whose default is another app keeps that app's handler. The
  ProgId rule from issue #610 stands.
- **Other places.** Photos, OneDrive, the Windows Photos app and other viewers are out of reach,
  as they should be.

## Options for the owner

- **A. Build both as above (recommended).** About 1.5 days. Adds the app-group entitlement on
  the Mac and the cache caveat in Settings.
- **B. Mac only.** Quick Look has the path and a clean sandbox. Explorer stays as today.
- **C. Neither.** Settings says "Explorer and Finder previews are not blurred."

Chosen: A (owner, 2026-12-22). Settings → Local search → Sensitive content now carries the cache
caveat in its footnote.
