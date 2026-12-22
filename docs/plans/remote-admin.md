# Administering the server from another computer

**Status: slices 0–3 built (2026-12-01; the Mac's sheet unverified until macOS CI), the Windows sheet built 2026-12-07, the shares' Trash 2026-12-14 (§3b); slices 4–5 planned.** The owner's ask, 2026-11-30: "a remote
client should be able to manage settings of the host from its MediaViewer app … I should just have to
put in the admin passphrase. It should let me update the device's software, manage users and other
settings as I would", and "control AI indexing / pause / start it as part of this". The owner's
case: the host is a Windows PC, the client a Mac, and updates work **from anywhere**, not only at home.

Until now only the host's own card (`src/addons/phone/desk.cpp`, the owner key) could send
`serve_admin`. [self-host-users-smb.md](self-host-users-smb.md) §12 listed this as not built.

## 1. Who may (built)

- **A computer only.** The device paired as a desktop (`pair_msg::kind = desktop`, so `device_shares`
  lists it and it is not `gone`), paired **for good**: no end, every folder, not by a guest code
  (`server::state::may_admin_remotely`). A phone is never offered it: a phone is never told the
  salt, so a lost phone gives nothing to guess against.
- **Behind the owner's passphrase, always.** The service offers `kAdminOp` in the caps. Until that
  session unlocks, `admin()` answers it only `owner_status`, `challenge`, `unlock` and `lock`.
  Everything else is `needs-unlock`, reading included. With **no** passphrase set it is
  `no-passphrase`, even though the owner's own key would be enough there (call C4).
- **The same unlock as the owner's.** It is the Argon2id challenge bound to the session's handshake,
  lasts ten minutes of steady time, and ends with `lock` or a changed passphrase. Wrong guesses
  count toward the one owner lock-out (`owner_lockout`), so a stolen Mac can lock the owner out
  for a while, never in. Removing the Mac on the host's card ends it.
- **The host sees it.** `devices` and `grants` mark a device with a live remote unlock
  `"admin_now":true`, and `stats().remote_unlocks` counts them.
- **Its role stays its own.** The caps say `view` or `change`, never `admin`; that word stays the
  owner's session.

Tests: `[remote-admin]` in `tests/test_phone_pairing.cpp` (a computer behind the passphrase, a
phone never, a guest or timed computer never) and `tests/test_desktop_client.cpp` (the Mac's library
unlocks, and again after the host restarts, with nothing typed).

### Why a computer is refused (built, 2026-12-14)

The owner's Mac was refused with no reason: it paired on 2026-11-27, the day before the service
began keeping its computers (`device_shares`, 0.1.48), so to the service it is a phone, and a
phone is never offered admin (nor a share login at home). A device that asks for `kAdminOp` and
is not given it now gets `admin_refused` in its caps: `not-computer`, `limited` (an end date or
only some folders) or `guest`. Each names only what the device already knows of its own pairing.
Older clients ignore the field; from an older service the client says `older` and keeps the old
words. The owner fixes `not-computer` on the host: Phone access → the device's row → **This is a
computer** (`serve_admin set_computer`, behind the unlock), which adds it to `device_shares` with
the access it has. The client asks afresh (a reconnect) when the sheet opens and admin was not
offered, so the change shows without a relaunch. Settings → Servers on both desktops lists each
paired server with its state, role and this answer, with Administer… and Forget….

## 2. The Mac's side (built: core only)

- `mobile::service_config::admin` asks for `kAdminOp`; `remote::library`'s links always do.
- `link_session::unlock(passphrase)` runs Argon2id on the calling thread and keeps the signer in
  memory only, for the unlock's ten minutes. `admin(json)` sends one request. When a new session
  after a drop or a host restart says `needs-unlock`, it unlocks again with the kept key and asks
  once more. A definite `passphrase` / `passphrase-changed` forgets the key. `lock()` forgets it and
  tells the service.
- `remote::library::admin_offered / admin_unlock / admin / admin_lock (server id)`.

## 3. The Mac's sheet (built: devices and people)

- **Bridge:** `mv_chrome_remote_admin_*` in `mv_chrome_bridge.h` and `main_mac.mm`, beside the
  other `mv_chrome_remote_*` calls, over the library calls above. Every call runs on a worker.
- **Entry:** "Administer This Server…" in `RemoteServerRow`'s context menu (`FolderTreeView.swift`),
  while the server is online. The sheet (`ServerAdminSheet.swift`) asks `admin_offered` and says
  plainly when it is not (an older server, a guest pairing). Not yet: a row in Settings → Servers.
- **Sheet:** the passphrase in a `SecureField`, never kept by the chrome. Then sections that call the
  verbs the host's card already uses:
  - phones and computers: rename, role, belongs to, remove, guest code;
  - people;
  - folders: roles and backup;
  - phone lock, relay and VPN;
  - **Updates** and **AI indexing** (slices 4–5).

  The host-only parts of the card stay on the host: set up this computer, drives, DuckDNS and the
  share's Finish… step (UAC).

## 3a. The Windows sheet (built: devices and people)

Until 2026-12-07 only the Mac had a sheet, so a Windows PC paired to a Windows host could not
administer it at all.

- **ABI 0.47:** `mv_remote_admin_offered / _unlock / _request / _lock / _own_key`
  (`src/abi/remote_abi.cpp`), the Mac bridge's contract: one JSON line from `remote::admin_line`
  (shared with nothing else yet; the Mac's `MvAdminLine` is the same text). A line longer than the
  buffer is cut with MV_OK, never asked for again. The C# chrome normalises the passphrase to NFC
  (`string.Normalize(FormC)`, `RemoteNative.AdminUnlock`), zeroes its UTF-8 copy after the call,
  and the core zeroes its own.
- **Entry:** the folder tree's server row, right-click or Shift+F10 / the menu key: "Administer This
  Server…" while it is online, and Forget (`IslandHost.Remote.cs`).
- **Sheet:** `IslandHost.ServerAdmin.cs`, centred like the export sheet, with the Mac's states and
  words ("this PC" for "this Mac"): asking, not offered, the passphrase (a `FakeInput` with
  `Secret`; PasswordBox fail-fasts in the islands), no passphrase / wrong / locked out until, then
  phones and computers (this PC marked and never removable, rename, role, belongs to, remove; no
  role on a phone that backs up) and people (add, role, remove). Rename, Remove and Add Person ask
  inside the sheet. Every native call runs on a worker; Done, Lock, Esc or any close locks.
  Answers, lists, words and verbs: `src.managed/Shared/ServerAdminWords.cs`, tested in
  `ServerAdminWordsTests`.

## 3b. A shared folder's trash (built 2026-12-14, #834)

Both sheets end with a **Trash** section (`ServerAdminTrash.swift` with `ServerTrashWords.swift`;
`IslandHost.ServerTrash.cs` with `ServerAdminWords`' trash block). It lists each shared folder from
`roots` with its trash's size; Show lists its files by deletion day, newest first, with Restore per
file and Show More for the next page; "Empty Trash…" asks with the count and size; "Empty
automatically" sets Never, 30, 90 or 365 days (`set_trash_days`). Owner calls 2026-12-14: owner and
unlocked admin only (never a `change` device or a phone), emptied by hand or by the owner's
age setting (off by default), desktops only (the phone later). The verbs go through the same
`mv_remote_admin_request` / `mv_chrome_remote_admin_request` as the rest; no new ABI. The server's
side: design/28 "A shared folder's trash".

## 4. Updates from the Mac (planned)

Facts found (2026-11-30):

- The app updates through Velopack, only from inside a running MediaViewer.exe: the managed
  `UpdateService`, per user, never UAC.
- Add-ons update one by one from the C# chrome (`IslandHost.Addons.cs` `DownloadAndInstall`); there
  is no "update all".
- Nothing outside the app can start either one.
- The host service and the app share only files in `<data>/host` (`host.json`, `state.json`).

So:

- **Host:** new verbs `app_status` and `app_update`. The service hands them to a callback the host
  child gives it (`serve::server::options`; nothing app-specific in `serve`). The host writes the
  request to `<data>/host/app_requests.json` and reads `<data>/host/app.json`. If no app has written
  a heartbeat in 30 s, it starts the app's `--background` copy from `host.json`'s `app_path`, which
  Phone access writes as it writes `convert_helper`.
- **App (Phone access, in the app process):** every 2 s it reads the requests and writes `app.json`
  (version, update phase, add-ons with updates, the AI's status). It hands an update to the chrome:
  check now, stage, install every add-on update offered, then apply on exit and restart with
  `--background`, as `apply_update_in_background` already does.
- **After:** the host checks that it is serving again (slice 0 below), and the sheet shows the new
  versions when the app's heartbeat returns.

## 5. AI indexing from the Mac (planned)

Facts found (2026-11-30):

- Indexing runs only in the app process, in the `mv_ai` pack.
- Pause is in memory only (`engine::pause`).
- There is no status file other than `resume.json`.

So:

- The same two files carry `ai_status` (state, done and total, rate, the current folder by its
  label, paused) and `ai_control {pause | resume | start | rescan}`.
- Phone access hands each one to the AI pack through the add-on host bridge: `mv.ai.1` `pause`,
  `set_setting("start")`, `set_setting("resume_root", 0)` and `root_rescan`.
- Pause from the Mac is kept across restarts (a new saved key). Otherwise a paused PC would start
  indexing again after its update.

## 0. The update that needed a reboot (built)

The host supervisor saw its program replaced, stopped its service and ended 75, then waited for the
login entry to start it again. On Windows that entry is a Task Scheduler task that repeats only
every 5 minutes, so phones could not connect for up to 5 minutes, and until a reboot if the
repetition was lost.

On Windows the supervisor now starts the new version itself, at once. It is detached and out of
Task Scheduler's job, the lock is released first, and the new copy waits 2 s for it. If it cannot
start, it ends 75 as before. macOS (launchd `KeepAlive`) and Linux (systemd `Restart=on-failure`)
are unchanged: they restart on 75 themselves, and systemd would kill a process left behind.
`host_proc.h` `start_on_its_own`.
