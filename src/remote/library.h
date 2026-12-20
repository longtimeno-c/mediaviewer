// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Another desktop opens the host's drives (docs/plans/desktop-client.md, issue
// #686): the paired servers (a self-hosted computer's `driftwire host` or a
// Synology's `driftwire serve`), one phone-style link to each
// (mobile::link_session: the route race, the relay, the direct-path upgrade,
// reconnect, range reads), their folders listed as `remote:` keys
// (remote/key.h), tiles made here from range reads, and originals fetched into
// a disk cache by content identity (remote/cache.h).
//
// Changing files (plan §6): a device the server lets "change" adds, makes
// folders, moves, renames and deletes (into the server's trash) through the
// service's change ops, in the named folders it marks writable; every other
// device is read-only, as before. Every call that can block says so and runs on a worker, never the
// UI or render thread (rule 1). Nothing here logs a path, a name or an
// address (rule 6). Portable (D9): no OS header, no host type.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/job_system.h"
#include "core/result.h"
#include "mobile/link.h"
#include "remote/cache.h"
#include "remote/key.h"
#include "wire/secrets.h"

namespace mv::remote {

// How a server is doing, as its row says it.
enum class reach : std::uint8_t {
  unknown,        // not tried since launch
  online,
  unreachable,    // nothing answered (offline, asleep, another network without a route)
  access_ended,   // revoked, or a limited pairing whose time is up
  wrong_service,  // answered with a key that is not the one paired
  too_old,        // the service is older than this app needs
};
[[nodiscard]] const char* reach_name(reach r) noexcept;

// What the host says when a server's folder or a pairing did not work
// (docs/plans/desktop-client.md §3 "Unreachable, offline, ended"), the same
// words on both hosts. `server` is the server's name.
[[nodiscard]] std::string open_problem_words(status st, reach r, std::string_view server);
[[nodiscard]] std::string pair_problem_words(status st, std::string_view server);
[[nodiscard]] std::string stale_words(std::string_view server);
// docs/plans/remote-admin.md: one answer of library::admin_unlock / admin as the hosts' chromes
// read it, one JSON line: {"ok":true,"answer":{...}} or {"ok":false,"error":"<status>","why":
// "<refusal's why>","refusal":{...}}, `refusal` the service's own JSON as it came ({} when none).
[[nodiscard]] std::string admin_line(const result<std::string>& r, const std::string& refusal);

struct server_info {
  std::string id;    // 16 hex: from the service's identity
  std::string name;  // the library's name in the code, else "Server"
  reach state = reach::unknown;
  std::int64_t paired_unix = 0;
  // What the server lets this desktop do (#686 §2, the service's caps): "view" (a desktop starts
  // so, owner call 1), "change" or "admin" once a host's admin grants it; "" until it has
  // answered this run, or from a service older than roles.
  std::string role;
  // The server's LAN "host:port" as last kept (servers.json), "" without one: where its SMB
  // shares are at home (remote/lan_share.h), also when it has not answered this run.
  std::string local;
  // Administering it from here (remote-admin.md): "offered", or why not: "not-computer" (it knows
  // this computer as a phone: paired before it kept its computers), "limited" (an end or only some
  // folders), "guest", "older" (a service that gives no reason); "" until it has answered this run.
  std::string admin;
};

struct folder {
  std::string key;
  std::string name;
  bool offline = false;  // a named folder whose drive is not there right now
};

struct file {
  std::string key;
  std::string name;
  std::uint64_t size = 0;
  std::int64_t mtime = 0;
};

// A remote folder's tile (docs/design/16 "Folder covers"): its counts and up to
// io::kFolderCovers files to show, those whose tiles are already made first.
struct folder_cover {
  bool listed = false;  // a listing was found (kept here, or listed now)
  std::uint32_t media = 0;
  std::uint32_t folders = 0;
  std::vector<struct file> covers;
};

struct listing {
  std::string title;  // the folder's own name (a named folder's label, the server's name)
  // The server did not answer: this is the folder as it was last listed here,
  // so what was fetched still opens; the host says the server is unreachable.
  bool stale = false;
  std::vector<folder> folders;
  std::vector<file> files;  // shown kinds only (the D5 listed set), hidden names left out
};

// A seekable read of one remote file: what a clip's poster reads through
// (player::byte_source adapts it in the host). One caller at a time.
class range_reader {
 public:
  [[nodiscard]] virtual result<std::size_t> read_at(std::uint64_t offset, std::span<std::uint8_t> out) = 0;
  [[nodiscard]] virtual std::uint64_t size() const noexcept = 0;
  virtual ~range_reader() = default;
};

struct config {
  std::string data_dir;   // servers.json (no key in it)
  std::string cache_dir;  // originals and tiles
  std::uint64_t cache_cap = 2ull << 30;
  std::string device_name = "Computer";  // what the service lists this desktop as
  // Keys live here; null: the OS store (Keychain, DPAPI) under kAppService.
  driftwire::secrets::store* store = nullptr;
  // A dev build tried against a throwaway server: keys in files in this folder instead (used
  // only when `store` is null and the folder is, or can be made, owner-only).
  std::string dev_keys_dir;
  bool loopback_only = false;  // the tests
  int connect_timeout_ms = 5000;
  // After a server failed to answer, calls fail at once for this long unless
  // they are the person's own (open, expand): a gallery of tiles must not
  // wait out a timeout each.
  int retry_after_ms = 10000;
  // The tile makers: the image pipeline's JPEG-512 from a still's bytes
  // (whole, or its head), and a clip's poster through a range reader. The
  // host wires image::make_thumb_jpeg and player::poster_frame; null leaves
  // that kind without a tile.
  std::function<result<std::vector<std::uint8_t>>(std::span<const std::uint8_t>, const job_context*)> still_tile;
  std::function<result<std::vector<std::uint8_t>>(range_reader&, const job_context*)> clip_tile;
  // A server answered after it had not this run (unknown, unreachable, ...): its id. Called on
  // the worker that connected, never under the library's locks; the host hands it on (the
  // Mac mounts the server's LAN share, remote/lan_share.h). Null: nothing.
  std::function<void(const std::string& server_id)> on_online;
  // Tiles that use the network at once, at most (issue #835): each is a round trip or a whole
  // original sharing the link with the viewer's own fetch. A tile waiting for its turn whose
  // cell has gone (its ctx cancelled, or `cancel` set) ends without a byte.
  int tile_fetches = 2;
};

// How the last connect reached a server (mobile::route_report, without the failures).
struct route_seen {
  std::string address;  // "host:port" that answered
  bool over_internet = false;
  bool relayed = false;
};

// What a code says before it is redeemed: shown so the person can compare
// the fingerprint with the host's card.
struct code_preview {
  std::string name;
  std::string fingerprint;
  std::int64_t expires = 0;
  bool already_paired = false;
};

using progress_fn = std::function<void(std::uint64_t done, std::uint64_t total)>;

class library {
 public:
  explicit library(config c);
  ~library();
  library(const library&) = delete;
  library& operator=(const library&) = delete;

  // The process's one library (the hosts). Configured once at launch; null
  // until then. Any thread.
  static void install(std::unique_ptr<library> lib);
  [[nodiscard]] static library* shared() noexcept;

  // Reads servers.json and the keys. BLOCKS (a file and the OS store): a worker.
  [[nodiscard]] expected load();

  // ---- pairing (docs/plans/desktop-client.md §5) -------------------------------
  // The code or the mediaviewer://pair#… link, pasted. No I/O.
  [[nodiscard]] result<code_preview> preview(std::string_view code_text, std::int64_t now_unix) const;
  // BLOCKS: the route race and the code redeemed, then saved. The new
  // server's id. status::invalid_arg: not a code; ::timeout: expired;
  // ::permission_denied: a wrong, spent or expired code, or the wrong
  // service; ::io: nothing answered; ::unsupported_format: too old;
  // ::internal: paired there, but the OS store would not keep the keys.
  [[nodiscard]] result<std::string> pair(std::string_view code_text, std::int64_t now_unix,
                                         const mobile::cancel_flag* cancel = nullptr);
  // BLOCKS (the OS store, servers.json, the cache): forgets a server here.
  // The service still lists this desktop until the owner removes it there.
  [[nodiscard]] expected forget(std::string_view server_id);

  // ---- what the rows show; never blocks --------------------------------------
  [[nodiscard]] std::vector<server_info> servers() const;
  [[nodiscard]] std::optional<server_info> server(std::string_view id) const;
  // How this run's latest connect to the server reached it; nullopt before one answered.
  [[nodiscard]] std::optional<route_seen> last_route(std::string_view id) const;
  // The server's login for this computer's own account on its LAN SMB share
  // (self-host-users-smb.md §12), as the live link's caps gave it at home; false otherwise.
  // Never kept: asked again at each mount. The caller wipes `password`. Never blocks.
  [[nodiscard]] bool share_login(std::string_view id, std::string& user, std::string& password) const;
  // The name a folder key is shown under: a named folder's label, a
  // subfolder's leaf, the server's name. "" when unknown.
  [[nodiscard]] std::string display_name(std::string_view key) const;
  // Bumped whenever a server is added, forgotten, or changes state.
  [[nodiscard]] std::uint64_t generation() const noexcept { return gen_.load(std::memory_order_acquire); }

  // ---- administering the server (docs/plans/remote-admin.md); every one BLOCKS ----
  // The owner's verbs on this computer's session, behind the owner's passphrase. unlock()
  // runs Argon2id here (about a second); admin() sends one {"do":...} request and returns its
  // JSON, re-unlocking with the key kept in memory for ten minutes after a drop. `refusal`
  // gets the service's {"why":...}: "no-passphrase", "needs-unlock", "passphrase",
  // "locked-out" (with "until"). status::not_found: no such server.
  [[nodiscard]] result<bool> admin_offered(std::string_view id);
  [[nodiscard]] result<std::string> admin_unlock(std::string_view id, const std::string& passphrase,
                                                 std::string* refusal = nullptr);
  [[nodiscard]] result<std::string> admin(std::string_view id, const std::string& request_json,
                                          std::string* refusal = nullptr);
  void admin_lock(std::string_view id);
  // This computer's own device key for the server, as the server's lists show it (64 hex),
  // so the sheet can say which row is this Mac. "" when unknown. Never blocks.
  [[nodiscard]] std::string own_key_hex(std::string_view id) const;

  // ---- reads; every one BLOCKS ------------------------------------------------
  // `person`: the person asked (opened, expanded), so a server in its retry
  // pause is tried again now.
  [[nodiscard]] result<listing> list(std::string_view folder_key, bool person = true,
                                     const mobile::cancel_flag* cancel = nullptr);
  // A JPEG-512 for a file key (docs/plans/desktop-client.md §3 "First pixel"):
  // from the tile cache, else a still's bytes (whole; a RAW over
  // kWholeTileBytes its head first, for its embedded preview), else a clip's
  // poster through range reads.
  // `cancel` (the viewer moved on) stops it as `ctx`'s cancel does, network waits included.
  [[nodiscard]] result<std::vector<std::uint8_t>> tile(std::string_view file_key, const job_context* ctx = nullptr,
                                                       const mobile::cancel_flag* cancel = nullptr);
  // A subfolder's cover (folder_cover above). From the listing kept on disk and the tiles
  // already made, no network; with `live`, a server that offers `thumb` lists a folder never
  // listed here once (kept like any listing) and its covers may be tiles still to make (from
  // `thumb`, a small JPEG each). Without `thumb`, covers are only tiles already made. BLOCKS.
  [[nodiscard]] result<folder_cover> cover(std::string_view folder_key, bool live = true,
                                           const mobile::cancel_flag* cancel = nullptr);
  // The tile's file when one was made (no network). For the viewer's first picture.
  [[nodiscard]] std::optional<std::string> cached_tile(std::string_view file_key);
  // The original, fetched whole into the cache if it is not there: its local
  // path. Two callers for one key share one fetch. `progress` gets bytes so far.
  [[nodiscard]] result<std::string> fetch(std::string_view file_key, const mobile::cancel_flag* cancel = nullptr,
                                          const progress_fn& progress = {});
  // The original's local path when it is already here whole (no network).
  [[nodiscard]] std::optional<std::string> cached(std::string_view file_key);
  // Size and mtime of a file key as last listed (no network); nullopt when
  // it was never listed this session.
  [[nodiscard]] std::optional<std::pair<std::uint64_t, std::int64_t>> stamp(std::string_view file_key) const;
  // A range of a file, straight from the service.
  [[nodiscard]] expected read_range(std::string_view file_key, std::uint64_t at, std::uint64_t length,
                                    const mobile::byte_sink& sink, const mobile::cancel_flag* cancel = nullptr);

  // ---- changing a server's folders (plan §6); docs/design/16 "Drag and drop into folders") ----
  // Whether this desktop may change files at `key` (a folder or a file in one) now: its
  // service has the change ops and says that named folder is writable for this device (which
  // a "view" role never is). Known once the server's folders were listed this run, read again
  // after a reconnect whose role changed; false until then. Never blocks.
  [[nodiscard]] bool can_write(std::string_view key) const noexcept;
  // Why not, in words a command can show: "" when it may.
  [[nodiscard]] std::string write_problem(std::string_view key) const;
  using change_refused = driftwire::serve::client::change_refused;
  // Each BLOCKS (a worker) and answers the new key. A refusal is the service's, typed in
  // `why` (serve_client.h): status::busy (something there is being written now: try again),
  // ::permission_denied (exists, not_allowed, path, ...), ::not_found, ::unsupported_format
  // (an older service), ::io. Afterwards the kept listings of the
  // folders it touched are dropped, and a moved or deleted file's stamp, so the next list
  // is the server's.
  // A local file into `folder_key` as `name` (" (2)" if that is taken: never a replace).
  // Resumes by itself after a dropped link or an offset refusal; `cancel` stops it, and a
  // later call with the same file goes on from what reached the server.
  [[nodiscard]] result<std::string> add_file(std::string_view folder_key, const std::string& local_path,
                                             const std::string& name, const mobile::cancel_flag* cancel = nullptr,
                                             const std::function<void(std::uint64_t sent)>& progress = {},
                                             change_refused* why = nullptr,
                                             std::int64_t taken = driftwire::serve::kNoTime,
                                             const std::string& asset = {}, bool* stamped = nullptr);
  // A Photos backup into `folder_key`, before it fetches: what another device (a phone backing up
  // the same library) has delivered there or is delivering now (serve::kClaimsOp; issue #818).
  // status::unsupported_format: an older service, or a folder that is not a backup folder.
  [[nodiscard]] result<driftwire::serve::claims_reply> claims(std::string_view folder_key,
                                                              const std::vector<driftwire::serve::asset_ref>& asks,
                                                              const std::vector<driftwire::serve::asset_ref>& drops);
  [[nodiscard]] result<std::string> make_folder(std::string_view parent_key, const std::string& name,
                                                change_refused* why = nullptr);
  // A file or folder to `name` in `to_folder_key` (the same server): a rename when the folder
  // is its own. A taken name is `exists`; nothing is replaced.
  [[nodiscard]] result<std::string> move(std::string_view key, std::string_view to_folder_key, const std::string& name,
                                         change_refused* why = nullptr);
  // Into the folder's trash on the server (only its owner empties it): where it went there.
  [[nodiscard]] result<std::string> remove(std::string_view key, change_refused* why = nullptr);
  // #832 S3: remove undone. `trash_rel` is remove's answer for `key`; the file goes back
  // under its old name, never replacing: false when a file of that name is there now.
  [[nodiscard]] result<bool> restore(std::string_view key, const std::string& trash_rel,
                                     change_refused* why = nullptr);
  // BLOCKS: one stat. Whether something is at `key` now.
  [[nodiscard]] result<bool> exists(std::string_view key);
  // The server's albums (docs/plans/albums.md §3.2): merges `put` there and returns what changed
  // after `since`. Connects when there is no link. [worker-thread]
  [[nodiscard]] result<driftwire::serve::client::albums_answer> albums(std::string_view server_id, std::int64_t since,
                                                                       const std::string& put);

  [[nodiscard]] disk_cache& cache() noexcept { return cache_; }

  static constexpr std::uint64_t kWholeTileBytes = 16ull << 20;
  static constexpr std::uint64_t kHeadTileBytes = 1ull << 20;

  // The tests: counters of what crossed the network.
  struct counters {
    std::atomic<std::uint64_t> bytes_read{0};
    std::atomic<std::uint64_t> whole_fetches{0};  // originals fetched whole and kept
    std::atomic<std::uint64_t> head_reads{0};
    std::atomic<std::uint64_t> listings{0};
    std::atomic<std::uint64_t> thumb_fetches{0};  // tiles the server made (`thumb`)
    std::atomic<int> tiles_running{0};            // tiles using the network now
    std::atomic<int> tiles_peak{0};               // the most at once
  };
  [[nodiscard]] const counters& stats() const noexcept { return stats_; }

 private:
  struct server_rt;
  struct fetch_state;
  [[nodiscard]] std::shared_ptr<server_rt> find(std::string_view id) const;
  // The live link, connecting when there is none; sets the server's state.
  [[nodiscard]] expected connect(server_rt& s, bool person, const mobile::cancel_flag* cancel);
  void set_state(server_rt& s, reach r);
  void keep_addresses(server_rt& s);  // after a connect: the caps' addresses into servers.json
  // servers.json: the text made under m_, written after it is let go, so a
  // row's name (display_name, on the main thread) never waits on the disk.
  // save_m_ is held across both, so two saves land in the order made.
  [[nodiscard]] std::string servers_json_locked() const;  // m_ held
  [[nodiscard]] expected write_servers(const std::string& text) const;
  [[nodiscard]] std::optional<identity> identity_of(std::string_view file_key);
  [[nodiscard]] std::string servers_file() const;
  [[nodiscard]] result<listing> list_live(server_rt& s, const key_parts& k, std::string_view folder_key, bool person,
                                          const mobile::cancel_flag* cancel);
  // The last listing of a folder, kept on disk for when its server does not answer.
  [[nodiscard]] std::string listing_file(std::string_view server, std::string_view folder_key) const;
  void keep_listing(std::string_view server, std::string_view folder_key, const listing& l) const;
  [[nodiscard]] std::optional<listing> kept_listing(std::string_view server, std::string_view folder_key);
  [[nodiscard]] expected fetch_into(server_rt& s, const key_parts& k, const identity& id,
                                    const mobile::cancel_flag* cancel, const progress_fn& progress);
  // The keys' store; nullptr where the OS has none (a build without its keychain group).
  [[nodiscard]] driftwire::secrets::store* store();
  // What the service says this device may change: from a roots() answer.
  void note_rights(server_rt& s, const std::vector<driftwire::serve::root_info>& roots);
  void forget_rights(server_rt& s);  // nothing may be changed there until asked again
  void recheck_rights(server_rt& s);  // after a not_allowed: a fresh hello and the roots
  // After a change: the kept listing of `folder_key` and, for a file key, its stamp.
  void forget_changed(std::string_view server, std::string_view folder_key, std::string_view item_key);
  [[nodiscard]] result<std::shared_ptr<server_rt>> live_server(const key_parts& k, const mobile::cancel_flag* cancel);

  config cfg_;
  disk_cache cache_;
  std::unique_ptr<driftwire::secrets::store> own_store_;
  mutable std::mutex m_;
  std::mutex save_m_;  // a whole save: its text under m_, then the write
  std::map<std::string, std::shared_ptr<server_rt>> servers_;  // under m_
  // The last listing's size and mtime per file key, and each named folder's label.
  mutable std::mutex stamps_m_;
  std::map<std::string, std::pair<std::uint64_t, std::int64_t>, std::less<>> stamps_;
  std::map<std::string, std::string, std::less<>> labels_;  // folder key -> label
  // Per server: the named folders this device may change ("<server>/<root>"), under stamps_m_.
  std::map<std::string, bool, std::less<>> writable_;
  std::mutex fetch_m_;
  std::map<std::string, std::shared_ptr<fetch_state>, std::less<>> fetching_;  // by file key
  std::atomic<std::uint64_t> gen_{1};
  counters stats_;
  // The tile fetches' turns (config::tile_fetches).
  std::mutex tile_m_;
  std::condition_variable tile_cv_;
  int tile_slots_used_ = 0;  // under tile_m_
  // Folders listed for their covers this run (cover(), live): once each.
  std::mutex covered_m_;
  std::set<std::string, std::less<>> covered_;
};

}  // namespace mv::remote
