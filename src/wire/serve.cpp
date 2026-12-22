// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "wire/serve.h"

#include <sodium.h>

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "wire/admission.h"
#include "wire/splice.h"
#include "wire/channel.h"
#include "wire/device_shares.h"
#include "wire/grants.h"
#include "wire/people.h"
#include "wire/known.h"
#include "wire/net.h"
#include "wire/keys.h"
#include "wire/owner_pass.h"
#include "wire/serve_backup.h"
#include "wire/serve_trash.h"
#include "wire/share_users.h"
#include "wire/udp_hub.h"
#include "core/json.h"
#include "io/content_hash.h"
#include "io/file_port.h"

namespace mv::driftwire::serve {

namespace {

using clock = std::chrono::steady_clock;

// A hello that is not all there this soon is not a phone's (it is about 1.2 KB).
constexpr int kHelloMs = 3000;
constexpr int kServeHelloMs = 5000;
// The desktop writing the claim's nonce over SMB, at most.
constexpr int kClaimProofMs = 12000;
// The desktop's answer to the passphrase step of a claim: a person may be
// typing it, then Argon2id runs (about a second at 256 MiB).
constexpr int kClaimAnswerMs = 120000;
// First messages remembered as seen, against a replay of a recorded one. Only
// ones that opened under the key go in, so a stranger cannot flush it.
constexpr std::size_t kSeenFirsts = 4096;
constexpr int kAcceptPollMs = 500;
// New connections per second across the whole service: the most hello work
// it will take on, whoever is asking.
constexpr double kGlobalPerSecond = 200.0;
constexpr double kGlobalBurst = 400.0;
constexpr int kBacklog = 128;
// A connection's hello gets at least this long before it can be evicted: a
// phone's hello has to be able to arrive.
constexpr auto kMinHelloAge = std::chrono::milliseconds(500);
// When full and no silent connection can go, a handshake that has had this
// long since its reply: past a normal round trip, inside kLibraryServerMs.
constexpr auto kMinReplyAge = std::chrono::milliseconds(1000);
constexpr std::size_t kLimitSources = 4096;  // remembered per limit, so one block cannot flush the table
constexpr int kReserveSockets = 128;
// Interactive chunks in a row before one bulk chunk, when both are waiting.
constexpr int kBulkEvery = 4;

// One per address, or per /64: a host with IPv6 owns a whole /64.
std::string source_of(const net::address& a) {
  std::string key(a.v6 ? 8 : 4, '\0');
  std::memcpy(key.data(), a.bytes.data(), key.size());
  return key;
}

// The coarser bucket: an IPv6 customer often holds a whole /48. Empty for
// IPv4, where the address is already the bucket (source_limit lets empty pass).
std::string block_of(const net::address& a) {
  if (!a.v6) return {};
  return std::string(reinterpret_cast<const char*>(a.bytes.data()), 6);
}

struct stream {
  std::uint32_t id = 0;
  op kind = op::read_range;
  bool bulk = false;
  bool busy = false;       // the pump is reading or sending it
  bool cancelled = false;
  std::uint32_t credit = 0;
  io::file_reader reader;
  std::uint64_t at = 0, remaining = 0, sent = 0;
  std::string body;  // list: its bytes, and how far they have gone
  std::size_t body_at = 0;
  std::uint64_t count = 0;
  bool truncated = false;
  // convert: waiting for the converter, then a segment's file (as read_range) or an end of
  // its own (the plan, a refusal), sent by the pump.
  bool waiting = false;
  bool has_end = false, end_sent = false;
  end_code end = end_code::ok;
  std::string end_json;
};

// Where the converter's answers find a session that may have ended since it asked.
class session_state;
struct convert_inbox {
  std::mutex m;
  session_state* s = nullptr;  // under m; null once the session stops
};

// A file a phone is writing into a backup folder (serve_backup.h).
struct write_stream {
  std::uint32_t id = 0;
  root_config root;      // the folder as it was when the write opened
  std::string dir;       // the folder the file goes into, made beneath the root
  std::string name;      // the name it is meant to have there
  std::string rel_dir;   // `dir` relative to the root ("" for the root), for the answer
  std::string part;      // the unfinished copy, beside it
  std::string hash;
  bool meta = false;     // the device's ledger copy: replaces, under the meta folder
  std::int64_t taken = kNoTime;  // when the photo was taken: the file's time once it is whole
  std::string asset;             // the photo's identity (kClaimsOp): its delivery is recorded under it
  std::chrono::steady_clock::time_point alive{};  // its claim last renewed (bytes still coming)
  std::uint64_t size = 0;
  std::uint64_t next = 0;   // the offset the next byte must have
  std::uint64_t held = 0;   // still held against the limit, not yet written
  std::uint32_t credit = 0; // bytes the client may still send
  io::file_writer out;      // the reader thread's alone once registered
  bool closed = false;
};

// The live connection: pre-auth until `ch` is set.
struct conn {
  std::shared_ptr<link> l;
  std::string source, block;
  net::address from;
  // Through the person's own relay (docs/plans/nas-relay.md): the same
  // admission, but never this service's own network (no claim from away).
  bool relayed = false;
  // The device whose waiter it came through: only that device's handshake goes on.
  std::array<std::uint8_t, 32> relay_device{};
  bool udp = false;  // over a UDP stream (options::udp)
  std::chrono::steady_clock::time_point born = std::chrono::steady_clock::now();
  bool pending_released = false;  // the connection's thread's own
  // 0: its hello has not all arrived; 1: it has, the handshake is running;
  // 2: closed to make room; 3: past the handshake, or failed: never evicted.
  std::atomic<int> stage{0};
  std::chrono::steady_clock::time_point hello_at;  // written before stage becomes 1
  std::mutex m;
  std::unique_ptr<channel> ch;  // under m (set once)
  std::array<std::uint8_t, 32> device{};
  bool has_device = false;  // under m
  bool is_owner = false;    // set before its session starts
  // docs/plans/self-hosted.md "Tray": what this session read and wrote (file
  // bytes; one relaxed add per chunk, no lock), since when and how it came.
  std::atomic<std::uint64_t> bytes_read{0}, bytes_written{0};
  std::int64_t since_unix = 0;        // under m, with has_device
  server::usage_via via = server::usage_via::internet;  // under m, with has_device
  // A device with a limit (grants.h): the grant it came in with, set before
  // its session starts; nullopt for an unlimited one and the owner.
  std::optional<grants::grant> grant;
  // The owner's passphrase on this session (its session thread's own):
  // the challenge outstanding, and the unlock with the verifier it was for.
  owner::key32 nonce{};
  bool has_nonce = false;
  std::chrono::steady_clock::time_point nonce_at{};
  std::chrono::steady_clock::time_point unlocked_until{};  // steady: a clock set back never stretches it
  owner::key32 unlocked_pk{};
  std::int64_t unlocked_set = 0;
  // Another device's admin unlock (remote-admin.md), for other threads to see: until when, in
  // steady milliseconds (0: none). The owner's card lists it on the device.
  std::atomic<std::int64_t> remote_admin_until_ms{0};
  std::atomic<bool> done{false};
  std::thread t;
};

struct waiting_code {
  std::array<std::uint8_t, 32> hash{};
  clock::time_point deadline;
  grants::limit gives;  // a guest code's limit; none: an unlimited pairing
};

// The Catalogue root, which every grant may read (docs/plans/nas-owner-and-guests.md §5.2).
bool is_catalogue(const root_config& r) {
  // Either separator: a path that came from Windows (a config written by hand, a native
  // path) ends "\\.mediaviewer", and missing it would make the Catalogue an ordinary folder.
  const std::string_view name = kCatalogueFolder;
  if (r.label != kCatalogueLabel || r.path.size() <= name.size()) return false;
  const char sep = r.path[r.path.size() - name.size() - 1];
  return (sep == '/' || sep == '\\') && std::string_view(r.path).substr(r.path.size() - name.size()) == name;
}

std::array<std::uint8_t, 32> code_hash(std::string_view code) {
  std::array<std::uint8_t, 32> h{};
  crypto_generichash(h.data(), h.size(), reinterpret_cast<const unsigned char*>(code.data()), code.size(), nullptr, 0);
  return h;
}

bool lower_hex(std::string_view s, std::size_t n) noexcept {
  return s.size() == n && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::string new_root_id() {
  std::array<std::uint8_t, 8> b{};
  randombytes_buf(b.data(), b.size());
  std::string out(16, '0');
  sodium_bin2hex(out.data(), out.size() + 1, b.data(), b.size());
  return out;
}

}  // namespace

struct server::state {
  // The named folders change while sessions run (the owner's add_root and
  // remove_root): each request takes a snapshot, and a session keeps none.
  mutable std::mutex cfg_m;
  std::shared_ptr<const config> cfg_now;  // under cfg_m
  std::string service_name;
  [[nodiscard]] std::shared_ptr<const config> cfg() const {
    std::lock_guard lock(cfg_m);
    return cfg_now;
  }
  bool claimable = false, lan_only = false;
  std::function<bool(const net::address&)> own_network;
  std::function<bool(const config&)> save_config;
  std::string devices_lock;
  std::mutex devices_m, claim_m;
  std::mutex codes_m;
  std::vector<waiting_code> codes;  // under codes_m
  // Codes taken whose device is not saved yet: still "waiting" to the owner,
  // so the desktop never sees a spent code before the phone it added.
  int redeeming = 0;  // under codes_m

  [[nodiscard]] bool on_own_network(const net::address& a) const {
    if (own_network) return own_network(a);
    const auto nets = net::local_subnets();
    return net::on_link(a, nets);
  }
  [[nodiscard]] std::optional<std::array<std::uint8_t, 32>> owner() const {
    auto v = store->get(kOwnerName);
    if (!v || v->size() != 32) return std::nullopt;
    std::array<std::uint8_t, 32> k;
    std::memcpy(k.data(), v->data(), k.size());
    return k;
  }
  // Single use: it is gone from the list before anything else can look.
  // The limit it gives (none: an unlimited pairing), or nullopt.
  [[nodiscard]] std::optional<grants::limit> take_code(std::string_view code, bool redeem = false) {
    if (!lower_hex(code, kPairCodeChars)) return std::nullopt;
    const auto want = code_hash(code);
    const auto now = clock::now();
    std::lock_guard lock(codes_m);
    std::erase_if(codes, [&](const waiting_code& c) { return c.deadline <= now; });
    for (auto it = codes.begin(); it != codes.end(); ++it) {
      if (sodium_memcmp(it->hash.data(), want.data(), want.size()) == 0) {
        grants::limit gives = it->gives;
        codes.erase(it);
        if (redeem) ++redeeming;
        return gives;
      }
    }
    return std::nullopt;
  }
  // The file lock against `serve add` / `serve revoke`, when there is one.
  [[nodiscard]] std::unique_ptr<net::instance_lock> lock_devices() const {
    return devices_lock.empty() ? nullptr : net::try_lock_instance(devices_lock);
  }
  [[nodiscard]] bool may_change_devices(std::unique_ptr<net::instance_lock>& held) const {
    held = lock_devices();
    return devices_lock.empty() || held != nullptr;
  }
  [[nodiscard]] bool add_device(const std::string& name, const std::array<std::uint8_t, 32>& key, bool& full);
  // Puts a device on the right list (grants.h): unlimited (`g` nullopt) in
  // the paired list, limited in the grants, never both. `full`: no room.
  [[nodiscard]] bool set_access(const std::string& name, const std::array<std::uint8_t, 32>& key,
                                const std::optional<grants::grant>& g, bool& full);
  enum class access { none, full, live, expired, unreadable };
  struct device_access {
    access a = access::none;
    std::optional<grants::grant> g;
  };
  // `retry`: a device on neither list is read once more after 50 ms (the command line
  // moving it between them); the write path does not wait for that.
  [[nodiscard]] device_access access_of(const std::array<std::uint8_t, 32>& key, bool retry = true);
  struct lists {
    std::vector<known::device> devices;
    std::vector<grants::grant> limited;
    bool grants_ok = false;
  };
  [[nodiscard]] lists read_lists();
  // Why a running session must end now, or nullptr.
  [[nodiscard]] const char* verdict(const lists& l, const conn& c, std::int64_t t) const;
  [[nodiscard]] std::shared_ptr<const config> cfg_for(const std::optional<grants::grant>& g) const;
  [[nodiscard]] bool publish_config(config next);
  // Every session but `except`: the named folders changed under it.
  void cut_sessions(const conn* except);
  // The claim keys on the share, each with the named folder it was found under.
  [[nodiscard]] std::vector<std::pair<std::array<std::uint8_t, 32>, std::string>> claim_tokens() const;
  void run_claim(conn& c, std::unique_ptr<channel> ch, const std::string& folder);
  void send_claimed(channel& ch);
  // A serve_pair from a device that is not unlimited (`m`): spends the code
  // and puts the device on the list its limit says. `live`: the device has a
  // live grant, so a code that is no good is not a refusal (it goes on, as an
  // unlimited phone that scans again does). False: refused, and said.
  enum class redeemed { paired, bad_code_live, refused };
  [[nodiscard]] redeemed redeem(channel& ch, const std::array<std::uint8_t, 32>& peer, const message& m, bool live);
  [[nodiscard]] std::pair<end_code, std::string> admin(conn& c, std::string_view request);

  // ---- each paired computer's share account (self-host-users-smb.md §12) ----
  // What its pairing lets it do, in the share's words: "view" or "change", and the labels of
  // its folders (nullopt: all).
  [[nodiscard]] device_shares::want want_of(const device_access& acc) const;
  // A computer paired (listed for an account) or unpaired (its account marked to go).
  void note_desk(const std::array<std::uint8_t, 32>& key, bool paired);
  // "ready", "waiting" (the elevated step must run), or "" for a phone.
  [[nodiscard]] std::string desk_word(const std::array<std::uint8_t, 32>& key, const device_access& acc);
  // Computers no longer paired whose made account is still on this computer (and whose password
  // they still hold), until the elevated step takes it away. They are on no list any more.
  [[nodiscard]] std::int64_t shares_leaving();

  // ---- the owner's passphrase (owner_pass.h) ----
  std::function<std::int64_t()> now_unix;
  std::function<clock::time_point()> now_steady;
  [[nodiscard]] clock::time_point steady() const { return now_steady ? now_steady() : clock::now(); }
  std::chrono::milliseconds min_answer_gap{1000};
  std::mutex pass_m;  // the lockout: read, changed and written under it
  clock::time_point last_answer[2]{};  // under pass_m: claim, owner
  enum which_counter : int { claim_counter = 0, owner_counter = 1 };
  [[nodiscard]] std::int64_t now() const { return now_unix ? now_unix() : static_cast<std::int64_t>(std::time(nullptr)); }
  // The counter's lock, if it is locked now (0: not).
  [[nodiscard]] std::int64_t locked_until(which_counter which);
  // A signed answer to `nonce`, checked and counted. `why` and `until` say
  // why not: "locked-out" (until), "slow-down", "passphrase".
  // `v` is the verifier the challenge was made from: one changed since (a
  // reset on the NAS while the answer was being typed) refuses it.
  [[nodiscard]] bool answer(which_counter which, const owner::verifier& v, const owner::signature& sig, const channel& ch,
                            const owner::key32& nonce, std::string& why, std::int64_t& until);
  // Whether `c` may make a change that adds access now (§3.4). Not: the
  // refusal to send.
  [[nodiscard]] std::optional<std::pair<end_code, std::string>> needs_unlock(conn& c);
  // remote-admin.md: whether this paired device may ask for the admin verbs (behind the unlock).
  [[nodiscard]] bool may_admin_remotely(const conn& c) { return admin_refusal(c) == nullptr; }
  // Why may_admin_remotely says no (kCapsAdminRefused), nullptr when it says yes.
  [[nodiscard]] const char* admin_refusal(const conn& c);
  void note_remote_unlock(conn& c);
  [[nodiscard]] bool remote_admin_now(const std::array<std::uint8_t, 32>& key);
  [[nodiscard]] std::string owner_fields();

  secrets::store* store = nullptr;
  bool loopback_only = false;
  int max_sessions = 32;
  int max_per_device = 8;
  int max_pending = 16;
  int per_minute = 30;

  std::array<std::uint8_t, 32> identity{}, access_key{};
  std::array<std::uint8_t, 32> identity_public{};  // what clients pin, and sign over
  std::unique_ptr<net::listener> listen;
  std::shared_ptr<udp_hub> udp;  // options::udp: sessions over UDP streams, on the same port number
  std::uint16_t port = 0;
  std::atomic<bool> stopping{false};
  source_limit limits{30, std::chrono::minutes(1), kLimitSources};
  source_limit block_limits{120, std::chrono::minutes(1), kLimitSources};
  double tokens = kGlobalBurst;  // the accept thread's
  clock::time_point tokens_at = clock::now();
  int per_source_pending = 4, per_block_pending = 8;

  std::atomic<int> pending{0}, sessions{0};
  // Sessions over UDP still in their handshake: their own budget, never TCP's (pending, the
  // tokens, the per-address tables). A UDP stream's source is whatever its first datagram
  // said, so spoofed opens may fill this; the phone then stays on TCP.
  std::atomic<int> pending_udp{0};
  int max_pending_udp = 4;
  std::mutex device_sessions_m;
  std::map<std::array<std::uint8_t, 32>, int> device_sessions;  // under device_sessions_m: sessions per device
  std::mutex conns_m;
  std::list<std::shared_ptr<conn>> conns;  // under conns_m
  std::map<std::array<std::uint8_t, 32>, std::pair<std::uint64_t, std::uint64_t>> ended_usage;  // under conns_m: read, written
  std::mutex source_m;
  std::map<std::string, int> in_flight;  // under source_m: handshakes per address

  std::mutex seen_m;
  std::vector<std::array<std::uint8_t, 32>> seen;  // under seen_m: a ring
  std::size_t seen_next = 0;                       // under seen_m

  std::mutex watch_m;
  std::condition_variable watch_cv;
  std::thread acceptor, watcher;

  // The trash's automatic emptying (#834, config::trash_days): at start, then once a UTC day.
  std::mutex trash_m;
  std::condition_variable trash_cv;
  bool trash_poke = false;  // under trash_m: the setting changed
  std::thread trasher;
  std::chrono::milliseconds trash_check{trash::kAutoCheckMs};
  void trash_loop();
  // Each folder's trash days `days` old or more, deleted now. The files gone.
  std::uint64_t empty_old_trash(std::int64_t days);

  std::atomic<std::uint64_t> n_evicted{0};
  std::atomic<std::uint64_t> n_accepted{0}, n_over{0}, n_hello{0}, n_key{0}, n_replay{0}, n_unpaired{0}, n_sessions{0};
  std::atomic<std::uint64_t> n_paired{0}, n_bad_codes{0}, n_wrong_pass{0}, n_unlocks{0}, n_expired{0}, n_remote_unlocks{0};
  std::atomic<std::uint64_t> n_relayed{0};

  // The person's own relay (docs/plans/nas-relay.md): one waiter per paired
  // device, each its own thread, kept by relay_loop.
  struct waiter {
    std::array<std::uint8_t, 32> device{};
    std::string relay;  // the "host:port" it was started for
    std::array<std::uint8_t, 16> key_id{};  // a hash of the relay key it was started with
    std::atomic<bool> stop{false};
    std::atomic<bool> done{false};
    std::thread t;
    // Its link to the relay while it registers and waits: stop() shuts it so
    // a quit never waits out a handshake or a re-registration.
    std::mutex live_m;
    std::shared_ptr<link> live;
  };
  std::function<result<std::unique_ptr<link>>(const std::string&, std::uint16_t, int)> relay_connect;
  std::function<void()> before_gather;  // the tests
  std::function<bool(const root_config&)> root_present;  // the host's (options::root_present)
  server::options::album_hooks albums;                    // the host's (options::albums)
  bool copy_moves = false;                                // the tests (options::copy_moves)
  std::function<void()> during_copy;                      // the tests (options::during_copy)
  std::function<std::string()> storage;  // options::storage
  std::mutex conv_m;
  std::shared_ptr<convert::service> conv;  // under conv_m (options::converter)
  std::shared_ptr<convert::service> converter() {
    std::lock_guard lock(conv_m);
    return conv;
  }
  std::shared_ptr<thumbs::service> thumb_maker;  // under conv_m (options::thumbs)
  std::shared_ptr<thumbs::service> thumbs_now() {
    std::lock_guard lock(conv_m);
    return thumb_maker;
  }
  // The NAS as a VPN host (options::vpn): this service's own forwarding relay,
  // started and stopped by the owner's set_vpn and at start, under vpn_m.
  bool vpn_offered = false;
  std::function<void(relay::server::options&)> vpn_tweak;
  std::mutex vpn_m;
  std::unique_ptr<relay::server> vpn_relay;  // under vpn_m
  std::uint16_t vpn_asked = 0;                // under vpn_m: the port it was started for
  // (Re)starts or stops it for `port` (0: off). False when it could not listen.
  bool apply_vpn_locked(std::uint16_t want);
  std::mutex admit_m;  // admit(): the listener and the relay's waiters, one at a time
  std::mutex relay_m;
  std::condition_variable relay_cv;
  std::list<std::unique_ptr<waiter>> waiters;  // the relay thread's
  std::thread relayer;
  bool relay_poke = false;  // under relay_m: the setting changed

  // Direct paths for relayed phones (nas-relay.md §9): one punch per device,
  // kMaxPunches at once, each on its own thread with its own port.
  struct punch {
    std::array<std::uint8_t, 32> device{};
    std::shared_ptr<net::tcp_rendezvous> rz;
    std::shared_ptr<std::atomic<bool>> done = std::make_shared<std::atomic<bool>>(false);
    std::thread t;
  };
  static constexpr std::size_t kMaxPunches = 4;
  std::mutex punch_m;
  std::list<punch> punches;  // under punch_m
  std::map<std::array<std::uint8_t, 32>, clock::time_point> punch_last;  // under punch_m: each device's last ask
  std::atomic<std::uint64_t> n_punched{0};
  std::atomic<std::uint64_t> n_udp{0};
  std::optional<std::pair<end_code, std::string>> upgrade(conn& c, std::uint32_t id, std::string_view request);
  std::vector<candidate> gather_candidates(net::tcp_rendezvous& rz);
  void stop_punches();

  ~state() {
    sodium_memzero(identity.data(), identity.size());
    sodium_memzero(access_key.data(), access_key.size());
  }

  bool fresh(std::span<const std::uint8_t> first) {
    std::array<std::uint8_t, 32> e;
    if (first.size() < e.size()) return false;
    std::memcpy(e.data(), first.data(), e.size());
    std::lock_guard lock(seen_m);
    if (std::find(seen.begin(), seen.end(), e) != seen.end()) {
      n_replay.fetch_add(1);
      return false;
    }
    if (seen.size() < kSeenFirsts) {
      seen.push_back(e);
    } else {
      seen[seen_next] = e;
      seen_next = (seen_next + 1) % kSeenFirsts;
    }
    return true;
  }

  backup::book book;  // phone backup: limits and unfinished copies, across sessions
  // The tests' stand-in for the grants (server::options::may_write); empty: the grants decide.
  std::function<bool(const std::array<std::uint8_t, 32>&)> may_write_override;
  // Whether this session's device may change files in `root` now: its role is "change"
  // (self-host-users-smb.md §9: unlimited, or a grant with `backup` on) and its grant reaches the
  // folder. Phone backup's writes into backup folders and kChangeOps's everywhere else alike.
  // Read fresh at each request, so a grant changed on the card applies to the next one. The
  // owner's session never; the Catalogue never.
  [[nodiscard]] bool device_may_write(const conn& c, const root_config& root) {
    if (c.is_owner || is_catalogue(root)) return false;
    if (may_write_override) return may_write_override(c.device);
    const auto acc = access_for_write(c.device);
    if (acc.a == access::full) return true;
    return acc.a == access::live && acc.g && acc.g->backup && acc.g->allows(root.id, false);
  }
  // The device's access, read from the store at most once a second per device (a backup opens
  // a write per file), and at once after this service changes a list. Within the watch's 2 s.
  std::mutex write_access_m;
  std::map<std::array<std::uint8_t, 32>, std::pair<clock::time_point, device_access>> write_access;  // under write_access_m
  [[nodiscard]] device_access access_for_write(const std::array<std::uint8_t, 32>& key) {
    const auto t = steady();
    {
      std::lock_guard lock(write_access_m);
      if (const auto it = write_access.find(key); it != write_access.end() && t - it->second.first < std::chrono::seconds(1)) {
        return it->second.second;
      }
    }
    auto acc = access_of(key, false);
    std::lock_guard lock(write_access_m);
    if (write_access.size() > 256) write_access.clear();
    write_access[key] = {t, acc};
    return acc;
  }
  void forget_write_access() {
    std::lock_guard lock(write_access_m);
    write_access.clear();
  }

  void accept_loop();
  // Takes a connection in through the limits, as the listener does (relayed:
  // keyed by its device token, never the service's own network).
  void admit(std::unique_ptr<link> l, const std::string& source, const std::string& block, const net::address& from,
             bool relayed, const std::array<std::uint8_t, 32>& relay_device = {}, bool over_udp = false);
  void stop_waiters();
  void relay_loop();
  void wait_at_relay(waiter& w, const std::string& relay_key);
  bool take_token(clock::time_point now) noexcept;
  bool evict_oldest_hello(clock::time_point now);
  void reap();
  void run(conn* c);
  void serve_connection(conn* c);
  void release_pending(conn& c);
  void session(conn& c, std::optional<message> hello);
  void watch_loop();
  void cut_unpaired();
};

// ---- a session ------------------------------------------------------------------------------

namespace {

class session_state {
 public:
  using albums_fn = std::function<result<std::pair<std::int64_t, std::string>>(std::int64_t since, std::string_view put)>;
  using album_file_fn = std::function<bool(std::string_view root, std::string_view rel)>;
  using send_fn = std::function<bool(msg, std::span<const std::uint8_t>)>;
  using config_fn = std::function<std::shared_ptr<const config>()>;
  using admin_fn = std::function<std::pair<end_code, std::string>(std::string_view)>;
  // The upgrade answers at once (a refusal), or later from its own thread (nullopt): its
  // gathering never holds up this session's reader (a clip's next range, a read).
  using upgrade_fn = std::function<std::optional<std::pair<end_code, std::string>>(std::uint32_t, std::string_view)>;
  // Phone backup: whether this session's device may write into a backup folder (its grant).
  using write_fn = std::function<bool(const root_config&)>;
  using converter_fn = std::function<std::shared_ptr<convert::service>()>;
  session_state(send_fn send, config_fn cfg, std::uint32_t ops, admin_fn admin = {}, upgrade_fn upgrade = {},
                backup::book* book = nullptr, const std::array<std::uint8_t, 32>& device = {}, write_fn may_write = {})
      : send_(std::move(send)), cfg_(std::move(cfg)), ops_(ops), admin_(std::move(admin)), upgrade_(std::move(upgrade)),
        book_(book), device_(device), device_id_(device_folder_id(device)), may_write_(std::move(may_write)) {
    inbox_->s = this;
  }
  ~session_state() {
    leave_inbox();
    join_commits();
  }
  // The server's converter, asked at each convert request (it may be turned off).
  void set_converter(converter_fn fn) { converter_ = std::move(fn); }
  using thumbs_fn = std::function<std::shared_ptr<thumbs::service>()>;
  void set_thumbs(thumbs_fn fn) { thumbs_ = std::move(fn); }

  // The tile maker's answer for stream `id` (a worker's thread, or the pump's on a hit).
  void thumbed(std::uint32_t id, thumbs::outcome o, const std::string& file) {
    io::file_reader reader;
    const bool opened = o == thumbs::outcome::ok && reader.open(file, io::read_mode::sequential).has_value();
    std::lock_guard lock(m_);
    for (auto& t : streams_) {
      if (t->id != id || t->kind != op::thumb || !t->waiting) continue;
      t->waiting = false;
      if (opened && reader.size() > 0 && reader.size() <= kMaxThumbBytes) {
        t->reader = std::move(reader);
        t->at = 0;
        t->remaining = t->reader.size();
      } else {
        t->has_end = true;
        t->end = o == thumbs::outcome::not_a_picture || o == thumbs::outcome::off ? end_code::unsupported
                 : o == thumbs::outcome::busy                                     ? end_code::too_many
                                                                                  : end_code::error;
        if (o == thumbs::outcome::not_a_picture) t->end_json = why_json(kWhyNotAPicture);
        if (o == thumbs::outcome::off) t->end_json = why_json(kWhyConvertOff);
      }
      cv_.notify_all();
      break;
    }
  }

  // The converter's answer for stream `id` (its worker's thread, or the pump's on a hit).
  void converted(std::uint32_t id, convert::outcome o, const std::string& file, const convert_plan* plan) {
    io::file_reader reader;
    bool opened = false;
    if (o == convert::outcome::ok && !plan) opened = reader.open(file, io::read_mode::sequential).has_value();
    std::lock_guard lock(m_);
    for (auto& t : streams_) {
      if (t->id != id || t->kind != op::convert || !t->waiting) continue;
      t->waiting = false;
      if (plan && o == convert::outcome::ok) {
        t->has_end = true;
        t->end_json = convert_plan_json(*plan);
      } else if (opened && reader.size() > 0) {
        t->reader = std::move(reader);
        t->at = 0;
        t->remaining = t->reader.size();
      } else {
        t->has_end = true;
        t->end = o == convert::outcome::not_a_clip ? end_code::unsupported
                 : o == convert::outcome::off      ? end_code::unsupported
                                                   : end_code::error;
        if (o == convert::outcome::not_a_clip) t->end_json = why_json(kWhyNotAClip);
        if (o == convert::outcome::off) t->end_json = why_json(kWhyConvertOff);
      }
      cv_.notify_all();
      break;
    }
  }
  // "Tray": file bytes sent and written are added here (the conn's own).
  void count_into(std::atomic<std::uint64_t>* read, std::atomic<std::uint64_t>* written) {
    read_ctr_ = read;
    write_ctr_ = written;
  }

  // The reader thread's: a message from the client. False: end the session.
  bool on_message(const message& m) {
    switch (m.type) {
      case msg::stream_open: {
        bool unknown = false;
        auto r = parse_open(m.body, unknown);
        if (!r) return false;  // a client that cannot make a request is not one
        if (unknown) return send_end(r->id, end_code::unsupported);
        const std::uint32_t id = r->id;
        bool full = false;
        {
          std::lock_guard lock(m_);
          // Writes count too: each holds an open file until its commit is done.
          full = opens_.size() + streams_.size() + live_writes_.load() + live_changes_.load() >= kMaxStreams;
          if (!full) {
            opens_.push_back(std::move(*r));
            cv_.notify_all();
          }
        }
        // No lock held across a send: the reader never waits on a write.
        return full ? send_end(id, end_code::too_many) : true;
      }
      case msg::stream_credit: {
        const auto c = parse_credit(m.body);
        if (!c) return false;
        std::lock_guard lock(m_);
        for (auto& o : opens_) {
          if (o.id == c->id) {
            o.credit = static_cast<std::uint32_t>(std::min<std::uint64_t>(std::uint64_t{o.credit} + c->bytes, kMaxStreamCredit));
            return true;
          }
        }
        if (c->id == opening_) {
          opening_credit_ = static_cast<std::uint32_t>(
              std::min<std::uint64_t>(std::uint64_t{opening_credit_} + c->bytes, kMaxStreamCredit));
          return true;
        }
        for (auto& s : streams_) {
          if (s->id == c->id) {
            const std::uint64_t total = std::uint64_t{s->credit} + c->bytes;
            s->credit = static_cast<std::uint32_t>(std::min<std::uint64_t>(total, kMaxStreamCredit));
            cv_.notify_all();
            break;
          }
        }
        return true;  // credit for a stream that has ended is not an error
      }
      case msg::stream_data:
        return on_write_data(m.body);
      case msg::stream_cancel: {
        const auto id = parse_cancel(m.body);
        if (!id) return false;
        std::lock_guard lock(m_);
        // Under m_, as open_write registers a write: a cancel never falls between the two.
        if (cancel_write(*id)) return true;
        std::erase_if(opens_, [&](const open_request& o) { return o.id == *id; });
        if (*id == opening_) opening_cancelled_ = true;
        for (auto it = streams_.begin(); it != streams_.end(); ++it) {
          if ((*it)->id == *id) {
            if ((*it)->busy) {
              (*it)->cancelled = true;
            } else {
              streams_.erase(it);
            }
            break;
          }
        }
        return true;
      }
      case msg::serve_admin: {
        const auto a = parse_admin(m.body);
        if (!a) return false;
        // A relayed phone asking for a direct path (nas-relay.md §9): its own op.
        if (upgrade_ && (ops_ & kUpgradeOp) != 0) {
          const auto d = json::parse(a->json, 4);  // {"do","candidates":[{"a","p"}]}
          if (const std::string* what = d ? d->str("do") : nullptr; what && *what == "upgrade") {
            if (auto now = upgrade_(a->id, a->json)) return send_end(a->id, now->first, now->second);
            return true;  // answered by the punch's thread
          }
        }
        // Only an owner's session has the handler; to anyone else the answer is no.
        if (!admin_ || (ops_ & kAdminOp) == 0) return send_end(a->id, end_code::refused);
        const auto [code, json] = admin_(a->json);
        return send_end(a->id, code, json);
      }
      default:
        return false;  // anything else after the hello is not this protocol
    }
  }

  // The harness: until nothing is left that can run (bounded).
  void settle() {
    for (int i = 0; i < 50; ++i) {
      {
        std::lock_guard lock(m_);
        if (opens_.empty() && opening_ == 0 && !runnable() &&
            std::none_of(streams_.begin(), streams_.end(), [](const auto& t) { return t->busy; })) {
          return;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  void stop() {
    leave_inbox();
    changes_stop_ = true;  // a change not yet begun is not begun now
    {
      std::lock_guard lock(m_);
      stopping_ = true;
      cv_.notify_all();
    }
    // Unfinished copies stay where they are, for the device to go on from.
    std::map<std::uint32_t, std::shared_ptr<write_stream>> left;
    {
      std::lock_guard lock(wm_);
      left.swap(writes_);
    }
    for (auto& [id, w] : left) close_write(*w);
  }

  // The commits already handed over finish (their files are whole); then the thread ends.
  void join_commits() {
    {
      std::lock_guard lock(cm_);
      commit_stop_ = true;
      ccv_.notify_all();
    }
    if (committer_.joinable()) committer_.join();
  }

  // The pump thread: opens requests, and moves bytes, one chunk at a time.
  void pump() {
    std::vector<std::uint8_t> buf(kDataHeaderBytes + kBulkChunk);
    for (;;) {
      std::optional<open_request> request;
      stream* picked = nullptr;
      {
        std::unique_lock lock(m_);
        cv_.wait(lock, [&] { return stopping_ || !opens_.empty() || runnable(); });
        if (stopping_) return;
        if (!opens_.empty()) {
          request = std::move(opens_.front());
          opens_.pop_front();
          // From here until open() is done the stream is in neither list.
          opening_ = request->id;
          opening_credit_ = 0;
          opening_cancelled_ = false;
        } else {
          picked = pick();
          if (!picked) continue;
          picked->busy = true;
        }
      }
      if (request) {
        if (!open(*request)) return;
        continue;
      }
      if (!step(*picked, buf)) {
        std::lock_guard lock(m_);
        stopping_ = true;
        return;
      }
      std::lock_guard lock(m_);
      picked->busy = false;
      if (picked->cancelled || finished(*picked)) {
        std::erase_if(streams_, [&](const std::unique_ptr<stream>& s) { return s.get() == picked; });
      }
    }
  }

 private:
  [[nodiscard]] bool can_run(const stream& s) const noexcept {
    if (s.busy || s.cancelled || s.waiting || finished(s)) return false;
    return s.has_end || s.credit > 0;
  }
  [[nodiscard]] bool runnable() const noexcept {
    return std::any_of(streams_.begin(), streams_.end(), [&](const auto& s) { return can_run(*s); });
  }
  [[nodiscard]] static bool finished(const stream& s) noexcept {
    if (s.kind == op::convert || s.kind == op::thumb) return !s.waiting && (s.has_end ? s.end_sent : s.remaining == 0);
    return s.kind == op::read_range ? s.remaining == 0 : s.body_at >= s.body.size();
  }

  void leave_inbox() {
    std::lock_guard lock(inbox_->m);
    inbox_->s = nullptr;
  }
  stream* pick() {
    const std::size_t n = streams_.size();
    stream* interactive = nullptr;
    stream* bulk = nullptr;
    std::size_t interactive_at = 0, bulk_at = 0;
    for (std::size_t i = 0; i < n; ++i) {
      const std::size_t idx = (cursor_ + i) % n;
      stream& s = *streams_[idx];
      if (!can_run(s)) continue;
      if (s.bulk && !bulk) {
        bulk = &s;
        bulk_at = idx;
      } else if (!s.bulk && !interactive) {
        interactive = &s;
        interactive_at = idx;
      }
    }
    if (interactive && (!bulk || since_bulk_ < kBulkEvery)) {
      cursor_ = interactive_at + 1;
      ++since_bulk_;
      return interactive;
    }
    if (bulk) {
      cursor_ = bulk_at + 1;
      since_bulk_ = 0;
      return bulk;
    }
    return nullptr;
  }

  static end_code end_for(status e) noexcept {
    return e == status::permission_denied ? end_code::refused : end_code::not_found;
  }

  // Whether a named folder is there now. Asked for `roots`, and after a
  // request on it failed, never before one: a working request costs nothing.
  bool root_online(const root_config& root) const {
    if (root_present_ && !root_present_(root)) return false;
    auto st = io::stat_beneath(root.path, "");
    return st && st->is_directory;
  }

 public:
  // The host's check of a folder's drive (server::options::root_present).
  void set_root_present(std::function<bool(const root_config&)> fn) { root_present_ = std::move(fn); }

 private:
  std::atomic<std::uint64_t>* read_ctr_ = nullptr;   // "Tray": the conn's, set before pump starts
  std::atomic<std::uint64_t>* write_ctr_ = nullptr;


  // A request on `root` failed with `e`: said as offline when its folder is
  // gone (a drive unplugged), so the phone can say so instead of "not found".
  bool send_failed(std::uint32_t id, const root_config& root, status e) {
    if (e != status::permission_denied && !root_online(root)) {
      return send_end(id, end_code::not_found, why_json(kWhyOffline));
    }
    return send_end(id, end_for(e));
  }

  bool send_end(std::uint32_t id, end_code code, std::string_view json = {}) {
    return send_(msg::stream_end, encode_end(id, code, json));
  }

  static const root_config* find_root(const config& cfg, const std::string& id) noexcept {
    for (const auto& r : cfg.roots) {
      if (r.id == id) return &r;
    }
    return nullptr;
  }

  // One request, from the pump. False ends the session.
  bool open(const open_request& r) {
    // Every way out of here leaves nothing marked as opening.
    struct finished_opening {
      session_state& s;
      ~finished_opening() {
        std::lock_guard lock(s.m_);
        s.opening_ = 0;
      }
    } opening_done{*this};
    if ((ops_ & op_bit(r.kind)) == 0) return send_end(r.id, end_code::unsupported);
    // Not streams: asked on serve_admin's frame only.
    if (r.kind == op::admin || r.kind == op::upgrade) return send_end(r.id, end_code::unsupported);
    // This request's view of the named folders, held until it has opened.
    const auto cfg = cfg_();
    if (r.kind == op::roots) {
      std::vector<root_info> out;
      for (const auto& c : cfg->roots) {
        root_info info{c.id, c.label};
        info.backup = c.backup;
        info.writable = may_change(c);
        info.offline = !root_online(c);
        out.push_back(std::move(info));
      }
      return send_end(r.id, end_code::ok, roots_json(out));
    }
    // Changing the folders: answered from the worker, with its own checks.
    if (r.kind == op::mkdir || r.kind == op::move || r.kind == op::remove || r.kind == op::restore) {
      return open_change(r, cfg);
    }
    if (r.kind == op::albums) return open_albums(r);
    const root_config* root = find_root(*cfg, r.root);
    // A guest scoped to albums reads an item its albums hold, in a folder it cannot list (§5).
    std::shared_ptr<const config> all;
    if (!root && (r.kind == op::stat || r.kind == op::read_range) && !r.meta && album_file_ && all_cfg_ &&
        !r.rel.empty() && safe_relative(r.rel) && album_file_(r.root, r.rel)) {
      all = all_cfg_();
      root = find_root(*all, r.root);
    }
    // Before any file is looked at.
    if (!root || (!r.rel.empty() && !safe_relative(r.rel))) return send_end(r.id, end_code::refused);
    // The meta folder: only a backup folder's, only to a device that may write there.
    if (r.meta && (!root->backup || !may_write(*root))) return send_end(r.id, end_code::refused, why_json(kWhyNotAllowed));
    if (r.kind == op::write) return open_write(r, *root);
    if (r.kind == op::claims) return open_claims(r, *root);
    if (r.kind == op::convert) return r.meta ? send_end(r.id, end_code::refused) : open_convert(r, *root);
    if (r.kind == op::thumb) return r.meta ? send_end(r.id, end_code::refused) : open_thumb(r, *root);
    const std::string rel = r.meta ? (r.rel.empty() ? std::string(kBackupMetaFolder) : std::string(kBackupMetaFolder) + "/" + r.rel) : r.rel;
    if (r.kind == op::read_range && rel.empty()) return send_end(r.id, end_code::refused);
    if (r.kind == op::stat) {
      auto st = io::stat_beneath(root->path, rel);
      if (!st) return send_failed(r.id, *root, st.error());
      stat_info info{st->size, st->mtime_unix, st->is_directory};
      if (root->backup && rel.empty() && may_write(*root)) book_->space(*root, info);
      return send_end(r.id, end_code::ok, stat_json(info));
    }
    auto s = std::make_unique<stream>();
    s->id = r.id;
    s->kind = r.kind;
    s->bulk = r.bulk;
    s->credit = r.credit;
    if (r.kind == op::list) {
      // Listings are held whole until they have gone: at most about one
      // kMaxListBytes per session, however many streams ask.
      std::size_t held = 0;
      {
        std::lock_guard lock(m_);
        for (const auto& t : streams_) held += t->body.size();
      }
      if (held >= kMaxListBytes) return send_end(r.id, end_code::too_many);  // no lock across a send
      auto children = io::list_beneath(root->path, rel, true);
      if (!children) return send_failed(r.id, *root, children.error());
      for (const auto& c : *children) {
        if (!safe_relative(c.name)) continue;  // a hidden name, or one no peer may ask for
        if (s->body.size() >= kMaxListBytes) {
          s->truncated = true;
          break;
        }
        s->body += list_line({c.name, c.size, c.mtime_unix, c.is_directory});
        ++s->count;
      }
    } else {
      if (auto opened = s->reader.open_beneath(root->path, rel); !opened) return send_failed(r.id, *root, opened.error());
      const std::uint64_t size = s->reader.size();
      s->at = std::min(r.at, size);
      s->remaining = std::min(r.length, size - s->at);
      if (s->remaining == 0) return send_end(r.id, end_code::ok, done_json(0));
    }
    if (r.kind == op::list && s->body.empty()) {
      // Nothing to stream: its own end, with the count.
      json::writer w2;
      w2.begin_object().key("count").integer(0).key("truncated").boolean(false).end_object();
      return send_end(r.id, end_code::ok, w2.str());
    }
    bool duplicate = false;
    {
      std::lock_guard lock(m_);
      opening_ = 0;
      if (opening_cancelled_) return true;  // cancelled while it was being opened
      s->credit = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(std::uint64_t{s->credit} + opening_credit_, kMaxStreamCredit));
      duplicate = std::any_of(streams_.begin(), streams_.end(), [&](const auto& t) { return t->id == r.id; });
      if (!duplicate) {
        streams_.push_back(std::move(s));
        cv_.notify_all();
      }
    }
    return duplicate ? send_end(r.id, end_code::bad_request) : true;
  }

  // ---- albums (docs/plans/albums.md §3) -------------------------------------------------------

  bool open_albums(const open_request& r) {
    if (!albums_) return send_end(r.id, end_code::unsupported);
    auto a = albums_(r.since, r.put);
    if (!a) {
      if (a.error() == status::permission_denied) return send_end(r.id, end_code::refused, why_json(kWhyNotAllowed));
      return send_end(r.id, end_code::bad_request);
    }
    auto s = std::make_unique<stream>();
    s->id = r.id;
    s->kind = op::albums;
    s->credit = r.credit;
    s->count = static_cast<std::uint64_t>(a->first);  // the end's "count": the service's revision
    s->body = std::move(a->second);
    bool duplicate = false;
    {
      std::lock_guard lock(m_);
      opening_ = 0;
      if (opening_cancelled_) return true;
      s->credit = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(std::uint64_t{s->credit} + opening_credit_, kMaxStreamCredit));
      duplicate = std::any_of(streams_.begin(), streams_.end(), [&](const auto& t) { return t->id == r.id; });
      if (!duplicate) {
        streams_.push_back(std::move(s));
        cv_.notify_all();
      }
    }
    return duplicate ? send_end(r.id, end_code::bad_request) : true;
  }

  // ---- convert (docs/plans/phone-clip-convert.md) -------------------------------------------

  bool open_convert(const open_request& r, const root_config& root) {
    const auto conv = converter_ ? converter_() : nullptr;
    if (!conv) return send_end(r.id, end_code::unsupported, why_json(kWhyConvertOff));
    // The same walk as a read: no link at any part. The helper gets the path it checked.
    auto st = io::stat_beneath(root.path, r.rel);
    if (!st) return send_failed(r.id, root, st.error());
    if (st->is_directory) return send_end(r.id, end_code::refused);
    convert::source src;
    src.path = root.path;
    if (!src.path.empty() && src.path.back() != '/' && src.path.back() != '\\') src.path += '/';
    src.path += r.rel;
    src.root_id = root.id;
    src.rel = r.rel;
    src.size = st->size;
    src.mtime = st->mtime_unix;
    auto s = std::make_unique<stream>();
    s->id = r.id;
    s->kind = op::convert;
    s->credit = r.credit;
    s->waiting = true;
    bool duplicate = false;
    {
      std::lock_guard lock(m_);
      opening_ = 0;
      if (opening_cancelled_) return true;
      s->credit = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(std::uint64_t{s->credit} + opening_credit_, kMaxStreamCredit));
      duplicate = std::any_of(streams_.begin(), streams_.end(), [&](const auto& t) { return t->id == r.id; });
      if (!duplicate) streams_.push_back(std::move(s));
    }
    if (duplicate) return send_end(r.id, end_code::bad_request);
    // Registered first: a cache hit answers on this thread, before these return.
    const auto inbox = inbox_;
    const std::uint32_t id = r.id;
    if (r.segment < 0) {
      conv->plan(src, [inbox, id](convert::outcome o, const convert_plan& p) {
        std::lock_guard lock(inbox->m);
        if (inbox->s) inbox->s->converted(id, o, {}, &p);
      });
    } else {
      conv->segment(src, static_cast<std::uint32_t>(r.segment), [inbox, id](convert::outcome o, const std::string& file) {
        std::lock_guard lock(inbox->m);
        if (inbox->s) inbox->s->converted(id, o, file, nullptr);
      });
    }
    return true;
  }

  // ---- thumb (issue #835) -------------------------------------------------------------------

  bool open_thumb(const open_request& r, const root_config& root) {
    const auto maker = thumbs_ ? thumbs_() : nullptr;
    if (!maker) return send_end(r.id, end_code::unsupported, why_json(kWhyConvertOff));
    // The same walk as a read: no link at any part. The maker gets the path it checked.
    auto st = io::stat_beneath(root.path, r.rel);
    if (!st) return send_failed(r.id, root, st.error());
    if (st->is_directory) return send_end(r.id, end_code::refused);
    thumbs::source src;
    src.path = root.path;
    if (!src.path.empty() && src.path.back() != '/' && src.path.back() != '\\') src.path += '/';
    src.path += r.rel;
    src.root_id = root.id;
    src.rel = r.rel;
    src.size = st->size;
    src.mtime = st->mtime_unix;
    auto s = std::make_unique<stream>();
    s->id = r.id;
    s->kind = op::thumb;
    s->credit = r.credit;
    s->waiting = true;
    bool duplicate = false;
    {
      std::lock_guard lock(m_);
      opening_ = 0;
      if (opening_cancelled_) return true;
      s->credit = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(std::uint64_t{s->credit} + opening_credit_, kMaxStreamCredit));
      duplicate = std::any_of(streams_.begin(), streams_.end(), [&](const auto& t) { return t->id == r.id; });
      if (!duplicate) streams_.push_back(std::move(s));
    }
    if (duplicate) return send_end(r.id, end_code::bad_request);
    // Registered first: a cache hit answers on this thread, before this returns.
    const auto inbox = inbox_;
    const std::uint32_t id = r.id;
    maker->thumb(src, r.edge, [inbox, id](thumbs::outcome o, const std::string& file) {
      std::lock_guard lock(inbox->m);
      if (inbox->s) inbox->s->thumbed(id, o, file);
    });
    return true;
  }

  // ---- writes (phone backup) ----------------------------------------------------------------

  [[nodiscard]] bool may_write(const root_config& root) const {
    if (!book_ || (ops_ & kWriteOp) == 0 || is_catalogue(root)) return false;
    return may_write_ ? may_write_(root) : book_->allowed(root, device_);
  }
  // Whether this device may change files in `root` (root_info.writable): write, mkdir, move, delete.
  [[nodiscard]] bool may_change(const root_config& root) const {
    if (!book_ || (ops_ & (kWriteOp | kChangeOps)) == 0 || is_catalogue(root)) return false;
    return may_write_ ? may_write_(root) : book_->allowed(root, device_);
  }

  static std::string why_json(const char* why, std::optional<std::uint64_t> have = std::nullopt) {
    json::writer w;
    w.begin_object().key("why").string(why);
    if (have) w.key("have").integer(static_cast<std::int64_t>(*have));
    w.end_object();
    return w.take();
  }

  static std::string name_json(std::string_view rel_dir, std::string_view name, bool existing, bool stamped = true) {
    json::writer w;
    w.begin_object().key("name").string(rel_in(rel_dir, name));
    if (existing) w.key("existing").boolean(true);
    // Its time could not be set to when the photo was taken: kept and tried again (who_has).
    if (!stamped) w.key("stamped").boolean(false);
    w.end_object();
    return w.take();
  }
  static std::string rel_in(std::string_view rel_dir, std::string_view name) {
    std::string rel(rel_dir);
    if (!rel.empty()) rel += '/';
    rel += name;
    return rel;
  }
  // This device's name for the other device's report ("" when the server has none for it).
  [[nodiscard]] std::string own_label() const {
    std::string label = book_ && book_->name_of ? book_->name_of(device_) : std::string();
    if (label.size() > kMaxLabelBytes) label.resize(kMaxLabelBytes);
    return label;
  }
  // Who has which photo (kClaimsOp): only in a backup folder, where phones back up.
  [[nodiscard]] static bool tracks_photos(const root_config& root) { return root.backup; }

  // kClaimsOp: what this device may fetch now, of the files it asks about (serve_who_has.h).
  bool open_claims(const open_request& r, const root_config& root) {
    if ((ops_ & kClaimsOp) == 0) return send_end(r.id, end_code::unsupported);
    if (!may_write(root)) return send_end(r.id, end_code::refused, why_json(kWhyNotAllowed));
    if (!tracks_photos(root)) return send_end(r.id, end_code::unsupported);
    if (!root_online(root)) return send_end(r.id, end_code::not_found, why_json(kWhyOffline));
    claims_reply out;
    out.answers = book_->who.claim(root, device_, own_label(), r.asks, r.drops, book_);
    out.unstamped = book_->who.retry_stamps(root);
    return send_end(r.id, end_code::ok, claims_json(out));
  }

  // The pump's: checks a write, makes its folder, finds an identical file
  // already there, holds its bytes, opens its unfinished copy, gives credit.
  bool open_write(const open_request& r, const root_config& root) {
    if (!may_write(root)) return send_end(r.id, end_code::refused, why_json(kWhyNotAllowed));
    const auto slash = r.rel.rfind('/');
    std::string rel_dir = slash == std::string::npos ? std::string() : r.rel.substr(0, slash);
    std::string name = slash == std::string::npos ? r.rel : r.rel.substr(slash + 1);
    if (name.size() > kMaxWriteName) return send_end(r.id, end_code::refused, why_json(kWhyName));
    if (r.meta) {
      // The one file the service replaces: this device's own ledger copy.
      if (rel_dir != device_id_ || name != kLedgerFile || r.size > kMaxLedgerBytes) {
        return send_end(r.id, end_code::refused, why_json(kWhyNotAllowed));
      }
      rel_dir = std::string(kBackupMetaFolder) + "/" + device_id_;
    }
    // At the folder's top there is no walk to fail, so its drive is looked
    // at here (one stat, as the walk's own open of the folder would be). A
    // mount point or a volume the host keeps is looked at before every write:
    // an unmounted one is an empty folder on the system disk, and the walk
    // would make the write's folders there.
    const bool guarded = root.mount || !root.volume.empty();
    if ((rel_dir.empty() || guarded) && !root_online(root)) {
      return send_end(r.id, end_code::not_found, why_json(kWhyOffline));
    }
    auto dir = rel_dir.empty() ? result<std::string>(root.path) : io::make_directories_beneath(root.path, rel_dir);
    if (!dir) return send_failed(r.id, root, dir.error());
    if (!r.meta) {
      // Already there under this name or a numbered one: nothing to send.
      if (const auto found = backup::find_existing(*dir, name, r.size, r.hash, book_)) {
        // An unfinished copy of it from this device is no use now: its own, so it goes.
        const std::string part = io::join_path(*dir, backup::part_name(name, device_id_));
        if (book_->claim(part)) {
          std::error_code ec;
          const auto p = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(part.data()), part.size()));
          const auto st = std::filesystem::symlink_status(p, ec);
          if (!ec && std::filesystem::is_regular_file(st)) {
            const auto bytes = std::filesystem::file_size(p, ec);
            if (!ec && std::filesystem::remove(p, ec) && !ec) book_->removed(root.id, bytes);
          }
          book_->drop(part);
        }
        // A copy from before the phone said when its photos were taken gets its time now (and a
        // copy another device sent without one). One that cannot take it is kept to try again.
        const std::string rel = rel_in(rel_dir, *found);
        const bool stamped = r.taken == kNoTime || book_->who.stamp_file(root, rel, r.taken);
        if (!r.asset.empty() && tracks_photos(root)) {
          book_->who.delivered(root, {r.asset, name}, rel, r.size, r.hash, device_, own_label());
        }
        return send_end(r.id, end_code::ok, name_json(rel_dir, *found, true, stamped));
      }
    }
    auto w = std::make_shared<write_stream>();
    w->id = r.id;
    w->root = root;
    w->dir = *dir;
    w->name = name;
    w->rel_dir = r.meta ? std::string() : rel_dir;
    w->part = io::join_path(*dir, backup::part_name(name, device_id_));
    w->hash = r.hash;
    w->meta = r.meta;
    w->taken = r.meta ? kNoTime : r.taken;
    w->asset = r.meta || !tracks_photos(root) ? std::string() : r.asset;
    w->size = r.size;
    if (!book_->claim(w->part)) return send_end(r.id, end_code::refused, why_json(kWhyBusy));
    struct unclaim {
      backup::book* b;
      std::string part;
      bool keep = false;
      ~unclaim() {
        if (!keep) b->drop(part);
      }
    } claimed{book_, w->part};
    // What this device already has of it.
    std::uint64_t have = 0;
    std::error_code ec;
    const auto part_path = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(w->part.data()), w->part.size()));
    const auto pst = std::filesystem::symlink_status(part_path, ec);
    bool exists = !ec && std::filesystem::exists(pst);
    if (exists) {
      if (!std::filesystem::is_regular_file(pst)) return send_end(r.id, end_code::error);
      have = std::filesystem::file_size(part_path, ec);
      if (ec) return send_end(r.id, end_code::error);
      if (have > r.size) {
        // Not the same file after all (the phone's copy changed): this device's own, so it goes.
        std::filesystem::remove(part_path, ec);
        if (ec) return send_end(r.id, end_code::error);
        book_->removed(root.id, have);
        have = 0;
        exists = false;
      }
    }
    if (r.at != have) return send_end(r.id, end_code::refused, why_json(kWhyOffset, have));
    const std::uint64_t left = r.size - have;
    switch (book_->reserve(root, left, r.meta)) {
      case backup::book::verdict::ok: break;
      case backup::book::verdict::limit: return send_end(r.id, end_code::refused, why_json(kWhyLimit));
      case backup::book::verdict::full: return send_end(r.id, end_code::refused, why_json(kWhyFull));
    }
    w->held = left;
    w->next = have;
    // An unfinished copy is gone on from, even an empty one (a write cancelled as it opened):
    // made anew, it would be taken for a name in use, and that file refused on every run.
    if (exists) {
      if (auto o = w->out.open_resume(w->part, have); !o) {
        book_->release(root.id, left);
        return send_end(r.id, end_code::error);
      }
    } else {
      auto o = w->out.create_new(w->part);
      if (!o || *o != io::rename_outcome::renamed) {
        book_->release(root.id, left);
        return send_end(r.id, end_code::error);
      }
      if constexpr (io::kHasHiddenFlag) (void)io::set_hidden(w->part, true);
    }
    claimed.keep = true;
    if (!w->asset.empty()) {
      book_->who.alive(root, {w->asset, name}, device_, own_label());
      w->alive = std::chrono::steady_clock::now();
    }
    ++live_writes_;
    w->credit = static_cast<std::uint32_t>(std::min<std::uint64_t>(left, kWriteWindow));
    const std::uint32_t credit = w->credit;
    // Registered, or let go, in one step with the cancel and stop checks: m_ then wm_, the
    // order the cancel takes them in, so neither a cancel nor stop() can fall between.
    enum class next_step { gone, duplicate, commit, credit } step = next_step::credit;
    {
      std::lock_guard lock(m_);
      opening_ = 0;
      if (stopping_ || opening_cancelled_) {
        step = next_step::gone;
      } else if (left == 0) {
        step = next_step::commit;
      } else {
        std::lock_guard wl(wm_);
        if (writes_.count(r.id) != 0) {
          step = next_step::duplicate;
        } else {
          writes_[r.id] = w;
        }
      }
    }
    switch (step) {
      case next_step::gone:
        close_write(*w);
        return true;
      case next_step::duplicate:
        close_write(*w);
        return send_end(r.id, end_code::bad_request);
      case next_step::commit:
        // Whole already: straight to the commit.
        (void)w->out.close();
        w->closed = true;
        hand_to_commit(std::move(w));
        return true;
      case next_step::credit:
        break;
    }
    return send_(msg::stream_credit, encode_credit(r.id, credit));
  }

  // The reader's: bytes of a write. False ends the session (bytes nobody asked for).
  bool on_write_data(std::span<const std::uint8_t> body) {
    const auto d = parse_data(body);
    if (!d) return false;
    std::shared_ptr<write_stream> w;
    {
      std::lock_guard lock(wm_);
      const auto it = writes_.find(d->id);
      if (it == writes_.end()) return true;  // cancelled, or refused: what was on the wire
      w = it->second;
    }
    const std::uint64_t n = d->bytes.size();
    if (d->offset != w->next || n > w->credit || n > w->size - w->next) return false;
    if (auto ok = w->out.write_at(d->offset, d->bytes); !ok) {
      drop_write(d->id);
      return send_end(d->id, end_code::error);
    }
    w->next += n;
    if (!w->asset.empty()) {
      // A big clip takes longer than a claim lasts: while its bytes come, it is this device's.
      const auto t = std::chrono::steady_clock::now();
      if (t - w->alive > std::chrono::seconds(30)) {
        w->alive = t;
        book_->who.alive(w->root, {w->asset, w->name}, device_, own_label());
      }
    }
    if (write_ctr_) write_ctr_->fetch_add(n, std::memory_order_relaxed);
    w->credit -= static_cast<std::uint32_t>(n);
    w->held -= n;
    book_->wrote(w->root.id, n);
    if (w->next == w->size) {
      {
        std::lock_guard lock(wm_);
        writes_.erase(d->id);
      }
      hand_to_commit(std::move(w));
      return true;
    }
    // Keep about a window in flight.
    const std::uint64_t want = std::min<std::uint64_t>(kWriteWindow, w->size - w->next);
    if (w->credit < want / 2) {
      const auto more = static_cast<std::uint32_t>(want - w->credit);
      w->credit += more;
      return send_(msg::stream_credit, encode_credit(d->id, more));
    }
    return true;
  }

  // The client gave up on it: the copy stays, unfinished, to go on from next time.
  bool cancel_write(std::uint32_t id) {
    std::shared_ptr<write_stream> w;
    {
      std::lock_guard lock(wm_);
      const auto it = writes_.find(id);
      if (it == writes_.end()) return false;
      w = it->second;
      writes_.erase(it);
    }
    close_write(*w);
    return true;
  }

  void drop_write(std::uint32_t id) {
    std::shared_ptr<write_stream> w;
    {
      std::lock_guard lock(wm_);
      const auto it = writes_.find(id);
      if (it == writes_.end()) return;
      w = it->second;
      writes_.erase(it);
    }
    close_write(*w);
  }

  void close_write(write_stream& w) {
    if (!w.closed) {
      (void)w.out.close();
      w.closed = true;
    }
    if (book_) {
      book_->release(w.root.id, w.held);
      w.held = 0;
      book_->drop(w.part);
    }
    --live_writes_;
  }

  void hand_to_commit(std::shared_ptr<write_stream> w) {
    run_later([this, w = std::move(w)] {
      const auto [code, json] = commit(*w);
      book_->drop(w->part);
      --live_writes_;
      // A session already gone cannot hear it; the copy is whole on disk either way.
      (void)send_end(w->id, code, json);
    });
  }

  // The worker's queue: write commits and changes, in order, off the pump (a hash or a copy
  // across volumes takes a while; this session's reads go on meanwhile).
  void run_later(std::function<void()> job) {
    std::lock_guard lock(cm_);
    jobs_.push_back(std::move(job));
    if (!committer_.joinable()) committer_ = std::thread([this] { commit_loop(); });
    ccv_.notify_all();
  }

  void commit_loop() {
    for (;;) {
      std::function<void()> job;
      {
        std::unique_lock lock(cm_);
        ccv_.wait(lock, [&] { return commit_stop_ || !jobs_.empty(); });
        if (jobs_.empty()) return;
        job = std::move(jobs_.front());
        jobs_.pop_front();
      }
      job();
    }
  }

  // ---- changing the shared folders (kChangeOps; serve_wire.h "changing") -------------------
  // Every path is a root id and a rel that passes safe_relative (no "..", no hidden part, no
  // absolute path), reached part by part with no link at any part (the *_beneath walks) before
  // anything is renamed. Which folder is inside which is decided by file identity (volume and
  // file number), never by comparing names: a case or normalisation variant of a name, or a
  // named folder lying inside another, is the same folder to it. Nothing here logs a path or a
  // name (rule 6).

  using answer = std::pair<end_code, std::string>;
  static answer refused_why(const char* why) { return {end_code::refused, why_json(why)}; }

  // The pump's: queued for the worker, which answers.
  bool open_change(const open_request& r, std::shared_ptr<const config> cfg) {
    ++live_changes_;
    run_later([this, r, cfg = std::move(cfg)] {
      const answer a = changes_stop_.load() ? answer{end_code::error, {}} : change(r, *cfg);
      --live_changes_;
      (void)send_end(r.id, a.first, a.second);
    });
    return true;
  }

  answer change(const open_request& r, const config& cfg) {
    const root_config* root = find_root(cfg, r.root);
    // A folder this device's grant does not reach is not in its view at all.
    if (!root || !may_change(*root)) return refused_why(kWhyNotAllowed);
    // Never the folder itself, never a hidden name (the trash, the backup meta folder, a part).
    if (r.meta || r.rel.empty() || !safe_relative(r.rel)) return refused_why(kWhyPath);
    if (!online_for_change(*root)) return {end_code::not_found, why_json(kWhyOffline)};
    switch (r.kind) {
      case op::mkdir: return make_folder(r, *root);
      case op::move: {
        const root_config* to = find_root(cfg, r.to_root);
        if (!to || !may_change(*to)) return refused_why(kWhyNotAllowed);
        if (r.to_rel.empty() || !safe_relative(r.to_rel)) return refused_why(kWhyPath);
        if (!online_for_change(*to)) return {end_code::not_found, why_json(kWhyOffline)};
        return move_entry(r, *root, *to);
      }
      case op::remove: return trash_entry(r, *root);
      case op::restore: {
        if (r.to_rel.empty() || !safe_relative(r.to_rel)) return refused_why(kWhyPath);
        return restore_entry(r, *root);
      }
      default: return {end_code::unsupported, {}};
    }
  }

  // A folder on a mount point or a volume the host keeps is looked at first: unmounted, it is
  // an empty folder on the system disk, and a change would land there.
  bool online_for_change(const root_config& root) const {
    return !(root.mount || !root.volume.empty()) || root_online(root);
  }

  static std::pair<std::string, std::string> split_rel(const std::string& rel) {
    const auto slash = rel.rfind('/');
    if (slash == std::string::npos) return {std::string(), rel};
    return {rel.substr(0, slash), rel.substr(slash + 1)};
  }
  static std::string path_of(const root_config& root, const std::string& rel) {
    return io::join_path(root.path, io::native_relative(rel));
  }
  // A source that could not be reached: a link at a part (refused), its drive gone, or not there.
  answer missing(const root_config& root, status e) const {
    if (e == status::permission_denied) return refused_why(kWhyPath);
    if (!root_online(root)) return {end_code::not_found, why_json(kWhyOffline)};
    return {end_code::not_found, {}};
  }
  // Holds names against every other session's change of them: two at once is "busy".
  struct claims {
    backup::book* book = nullptr;
    std::vector<std::string> held;
    bool take(const std::string& path) {
      if (!book->claim(kChangeClaim + path)) return false;
      held.push_back(kChangeClaim + path);
      return true;
    }
    ~claims() {
      for (const auto& h : held) book->drop(h);
    }
  };
  static constexpr const char* kChangeClaim = trash::kChangeClaim;  // a restore holds names as this does
  // Names a move's copy and a write's unfinished copy have: never carried, never walked into.
  static bool working_name(std::string_view name) {
    return name.ends_with(".mvpart") || name.ends_with(".mvmove");
  }

  static std::optional<io::file_id> id_of(const std::string& path) {
    auto id = io::identify_entry(path);
    if (!id || !id->known()) return std::nullopt;
    return *id;
  }
  // Whether the folder or file at `path` is `outer` or inside it: its own identity and each
  // folder above it, up to the top of the disk, compared with `outer`'s.
  static bool within(std::string path, const io::file_id& outer) {
    for (int i = 0; i < 256 && !path.empty(); ++i) {
      if (const auto id = id_of(path); id && *id == outer) return true;
      std::string up(io::parent_of(path));
      if (up == path) break;
      path = std::move(up);
    }
    return false;
  }
  // A folder that is, or holds, a named folder of this service (any of them, not only this
  // device's), or a folder below it on another volume (a drive mounted inside it): moving or
  // trashing it would carry a whole named folder or drive along, so it is refused.
  bool holds_a_root_or_drive(const root_config& root, const std::string& rel, const io::file_id& dir) const {
    const auto all = all_cfg_ ? all_cfg_() : cfg_();
    for (const auto& r : all->roots) {
      if (within(r.path, dir)) return true;
    }
    return crosses_volume(root.path, rel, dir.volume, 0);
  }
  static bool crosses_volume(const std::string& root, const std::string& rel, std::uint64_t volume, int depth) {
    if (depth > 64) return true;
    auto children = io::list_beneath(root, rel, true);
    if (!children) return true;  // a folder it cannot look into is not taken on trust
    for (const auto& c : *children) {
      if (!c.is_directory) continue;
      const std::string child = rel + "/" + c.name;
      const auto id = id_of(io::join_path(root, io::native_relative(child)));
      if (!id || id->volume != volume || crosses_volume(root, child, volume, depth + 1)) return true;
    }
    return false;
  }
  // A write still open, or another change, somewhere inside the folder at `path`.
  bool busy_beneath(const std::string& path) const {
    return book_->claimed_beneath(path) || book_->claimed_beneath(kChangeClaim + path);
  }
  // Whether a move's copy goes on: this session not ending, and the device still allowed both
  // ends (its grant read again at most once a second, and at once on a revoke).
  bool copy_may_go_on(const root_config& from, const root_config& to) const {
    return !changes_stop_.load() && may_change(from) && may_change(to);
  }

  answer make_folder(const open_request& r, const root_config& root) {
    if (split_rel(r.rel).second.size() > kMaxWriteName) return refused_why(kWhyName);
    if (auto st = io::stat_beneath(root.path, r.rel)) {
      if (st->is_directory) return {end_code::ok, name_json({}, r.rel, true)};
      return refused_why(kWhyExists);
    } else if (st.error() == status::permission_denied) {
      return refused_why(kWhyPath);
    }
    if (auto made = io::make_directories_beneath(root.path, r.rel); !made) {
      return made.error() == status::permission_denied ? refused_why(kWhyPath) : missing(root, status::io);
    }
    return {end_code::ok, name_json({}, r.rel, false)};
  }

  answer move_entry(const open_request& r, const root_config& from, const root_config& to) {
    const auto [to_dir, to_name] = split_rel(r.to_rel);
    if (to_name.size() > kMaxWriteName) return refused_why(kWhyName);
    const bool same_root = from.id == to.id;
    if (same_root && r.rel == r.to_rel) return refused_why(kWhyPath);
    auto src = io::stat_beneath(from.path, r.rel);
    if (!src) return missing(from, src.error());
    const std::string src_path = path_of(from, r.rel);
    const auto src_id = id_of(src_path);
    if (!src_id) return {end_code::error, {}};
    if (auto there = io::stat_beneath(to.path, r.to_rel)) return refused_why(kWhyExists);
    else if (there.error() == status::permission_denied) return refused_why(kWhyPath);  // a link on the way
    if (src->is_directory) {
      // Into itself or below itself: the deepest part of the destination already there, by
      // identity, before anything is made (a name differing only in case is the same folder).
      std::string probe = to_dir;
      while (!probe.empty() && !io::stat_beneath(to.path, probe)) probe = split_rel(probe).first;
      if (within(probe.empty() ? to.path : path_of(to, probe), *src_id)) return refused_why(kWhyPath);
      if (holds_a_root_or_drive(from, r.rel, *src_id)) return refused_why(kWhyPath);
    }
    claims held{book_, {}};
    if (!held.take(src_path)) return refused_why(kWhyBusy);
    if (src->is_directory && busy_beneath(src_path)) return refused_why(kWhyBusy);
    auto dir = to_dir.empty() ? result<std::string>(to.path) : io::make_directories_beneath(to.path, to_dir);
    if (!dir) return dir.error() == status::permission_denied ? refused_why(kWhyPath) : missing(to, dir.error());
    const std::string dst_path = io::join_path(*dir, to_name);
    if (!held.take(dst_path)) return refused_why(kWhyBusy);
    const auto dir_id = id_of(*dir);
    // A rename moves it on one volume. Only a destination on another volume (by identity, or
    // the tests' copy_moves between folders) is copied; any other failure of the rename is the
    // disk's, answered as such and never turned into a copy.
    const bool other_volume = dir_id && dir_id->volume != src_id->volume;
    const bool across = !same_root;
    const bool copy = other_volume || (across && copy_moves_);
    // What it adds to another folder: a backup folder's limit counts it, and a copy needs room.
    std::uint64_t bytes = 0;
    if (across || copy) bytes = src->is_directory ? io::tree_size(src_path).bytes : src->size;
    std::uint64_t reserved = 0;
    struct release {
      backup::book* b;
      const std::string& id;
      std::uint64_t& n;
      ~release() {
        if (n) b->release(id, n);
      }
    } unheld{book_, to.id, reserved};
    if ((across && to.backup) || copy) {
      switch (book_->reserve(to, bytes)) {
        case backup::book::verdict::ok: reserved = bytes; break;
        case backup::book::verdict::limit: return refused_why(kWhyLimit);
        case backup::book::verdict::full: return refused_why(kWhyFull);
      }
    }
    const auto placed = [&](std::uint64_t added, std::uint64_t taken) -> answer {
      // A backup folder counts what came in and what went (another folder's count is never kept).
      if (reserved) {
        const std::uint64_t in = std::min(added, reserved);
        book_->wrote(to.id, in);
        if (reserved > in) book_->release(to.id, reserved - in);
        reserved = 0;
      }
      if (across) book_->removed(from.id, taken);
      json::writer w;
      w.begin_object().key("name").string(r.to_rel).end_object();
      return {end_code::ok, w.take()};
    };
    if (!copy) {
      auto renamed = io::rename_no_replace(src_path, dst_path);
      if (!renamed) return {end_code::error, {}};
      if (*renamed != io::rename_outcome::renamed) return refused_why(kWhyExists);
      return placed(bytes, bytes);
    }
    // Copied into a hidden name beside the destination, every file flushed and read back from
    // the device, every folder's entries synced; renamed into place without replacing; and only
    // then is each source file removed, if it is as it was when it was copied.
    const std::string staging = io::join_path(*dir, "." + to_name + "." + device_id_ + ".mvmove");
    if (!held.take(staging)) return refused_why(kWhyBusy);
    std::vector<copied> files;
    std::vector<std::string> made;  // the staging's folders, each after what is in it
    const auto go_on = [&] { return copy_may_go_on(from, to); };
    // A leftover of this device's from a move that was cut off: its own, so it goes.
    (void)io::remove_tree(staging);
    (void)io::remove_file(staging);
    copy_end how = copy_end::failed;
    if (src->is_directory) {
      how = io::make_directories(staging) ? copy_tree(from.path, r.rel, staging, files, made, go_on, 0) : copy_end::failed;
      made.push_back(staging);
    } else {
      how = copy_file(from.path, r.rel, staging, files, go_on);
    }
    const auto drop_staging = [&] {
      if (src->is_directory) {
        (void)io::remove_tree(staging);
      } else {
        (void)io::remove_file(staging);
      }
    };
    if (how == copy_end::done) {
      for (const auto& d : made) {
        if (!io::sync_directory(d)) how = copy_end::failed;
      }
    }
    if (how != copy_end::done) {
      drop_staging();
      if (how == copy_end::stopped && !changes_stop_.load()) return refused_why(kWhyNotAllowed);
      return {end_code::error, {}};
    }
    if constexpr (io::kHasHiddenFlag) {
      if (!src->is_directory) (void)io::set_hidden(staging, false);
    }
    auto renamed = io::rename_no_replace(staging, dst_path);  // and its folder synced
    if (!renamed || *renamed != io::rename_outcome::renamed) {
      drop_staging();
      return renamed ? refused_why(kWhyExists) : answer{end_code::error, {}};
    }
    std::uint64_t added = 0, taken = 0;
    for (const auto& f : files) {
      added += f.size;
      const auto now = io::stat_beneath(from.path, f.rel);
      if (now && !now->is_directory && now->size == f.size && now->mtime_ns == f.mtime_ns &&
          io::remove_file(path_of(from, f.rel))) {
        taken += f.size;
      }
    }
    if (src->is_directory) {
      // Each source folder once it is empty, deepest first; one with something left stays.
      std::vector<std::string> source_dirs;
      collect_dirs(from.path, r.rel, source_dirs, 0);
      std::sort(source_dirs.begin(), source_dirs.end(),
                [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
      source_dirs.push_back(r.rel);
      for (const auto& d : source_dirs) {
        if (const auto st = io::stat_beneath(from.path, d); st && st->is_directory) {
          std::error_code ec;
          const std::string p = path_of(from, d);
          std::filesystem::remove(std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(p.data()), p.size())), ec);
        }
      }
    }
    return placed(added, taken);
  }

  struct copied {
    std::string rel;
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;
  };
  enum class copy_end : std::uint8_t { done, failed, stopped };

  // BLAKE3 of the file as the device has it: read uncached (not from the page cache the write
  // just filled), where the volume allows that; otherwise a plain read.
  static std::optional<std::string> hash_from_device(const std::string& path) {
    io::file_reader r;
    if (!r.open(path, io::read_mode::uncached)) {
      const auto h = backup::hash_file(path);
      return h ? std::optional<std::string>(h.value()) : std::nullopt;
    }
    io::aligned_buffer buf(1u << 20);
    if (buf.empty()) return std::nullopt;
    io::hasher h;
    for (std::uint64_t at = 0;;) {
      auto got = r.read_at(at, std::span<std::uint8_t>(buf.data(), buf.size()));
      if (!got) return std::nullopt;
      if (*got == 0) break;
      h.update(std::span<const std::uint8_t>(buf.data(), *got));
      at += *got;
      if (*got < buf.size()) break;
    }
    return h.finish().hex();
  }

  // One file, read as the walk reaches it, written to `into` (new), flushed, and read back from
  // the device: done only when what is there is what was read.
  copy_end copy_file(const std::string& root, const std::string& rel, const std::string& into,
                     std::vector<copied>& files, const std::function<bool()>& go_on) const {
    if (during_copy_) during_copy_();
    if (!go_on()) return copy_end::stopped;
    const auto st = io::stat_beneath(root, rel);
    if (!st || st->is_directory) return copy_end::failed;
    io::file_reader in;
    if (!in.open_beneath(root, rel)) return copy_end::failed;
    io::file_writer out;
    if (auto made = out.create_new(into); !made || *made != io::rename_outcome::renamed) return copy_end::failed;
    if constexpr (io::kHasHiddenFlag) (void)io::set_hidden(into, true);
    io::hasher h;
    std::vector<std::uint8_t> buf(1u << 20);
    std::uint64_t at = 0;
    for (;;) {
      if (changes_stop_.load()) return copy_end::stopped;
      auto got = in.read(buf);
      if (!got) return copy_end::failed;
      if (*got == 0) break;
      const auto bytes = std::span<const std::uint8_t>(buf.data(), *got);
      h.update(bytes);
      if (!out.write_at(at, bytes)) return copy_end::failed;
      at += *got;
    }
    if (!out.set_mtime(st->mtime_unix) || !out.flush_durable() || !out.close()) return copy_end::failed;
    const auto back = hash_from_device(into);
    if (!back || *back != h.finish().hex()) return copy_end::failed;
    files.push_back({rel, st->size, st->mtime_ns});
    return copy_end::done;
  }
  copy_end copy_tree(const std::string& root, const std::string& rel, const std::string& into, std::vector<copied>& files,
                     std::vector<std::string>& made, const std::function<bool()>& go_on, int depth) const {
    if (depth > 64) return copy_end::failed;
    auto children = io::list_beneath(root, rel, true);  // links are left out, and stay
    if (!children) return copy_end::failed;
    for (const auto& c : *children) {
      if (working_name(c.name)) continue;  // another device's unfinished copy stays where it is
      const std::string child = rel + "/" + c.name;
      const std::string target = io::join_path(into, c.name);
      copy_end e = copy_end::done;
      if (c.is_directory) {
        if (!io::make_directories(target)) return copy_end::failed;
        e = copy_tree(root, child, target, files, made, go_on, depth + 1);
        made.push_back(target);
      } else {
        e = copy_file(root, child, target, files, go_on);
      }
      if (e != copy_end::done) return e;
    }
    return copy_end::done;
  }
  static void collect_dirs(const std::string& root, const std::string& rel, std::vector<std::string>& out, int depth) {
    if (depth > 64) return;
    auto children = io::list_beneath(root, rel, true);
    if (!children) return;
    for (const auto& c : *children) {
      if (!c.is_directory) continue;
      const std::string child = rel + "/" + c.name;
      out.push_back(child);
      collect_dirs(root, child, out, depth + 1);
    }
  }

  // The folder's own trash, today's part: `<root>/.mediaviewer-trash/YYYY-MM-DD` (UTC).
  static std::string trash_day() {
    using namespace std::chrono;
    const year_month_day d{floor<days>(system_clock::now())};
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", static_cast<int>(d.year()), static_cast<unsigned>(d.month()),
                  static_cast<unsigned>(d.day()));
    return buf;
  }

  // Into the folder's trash by a rename on its own volume. What is in the trash still counts
  // against a backup folder's limit (it is on that disk, in that folder) until the owner empties
  // it, so a delete changes no count.
  answer trash_entry(const open_request& r, const root_config& root) {
    auto src = io::stat_beneath(root.path, r.rel);
    if (!src) return missing(root, src.error());
    const std::string src_path = path_of(root, r.rel);
    if (src->is_directory) {
      const auto src_id = id_of(src_path);
      if (!src_id) return {end_code::error, {}};
      if (holds_a_root_or_drive(root, r.rel, *src_id)) return refused_why(kWhyPath);
    }
    claims held{book_, {}};
    if (!held.take(src_path)) return refused_why(kWhyBusy);
    if (src->is_directory && busy_beneath(src_path)) return refused_why(kWhyBusy);
    const auto [rel_dir, name] = split_rel(r.rel);
    const std::string day = trash_day();
    const std::string in_trash = rel_dir.empty() ? day : day + "/" + rel_dir;
    const bool fresh = !io::stat_beneath(root.path, kTrashFolder);
    auto dir = io::make_directories_beneath(root.path, std::string(kTrashFolder) + "/" + in_trash);
    if (!dir) return dir.error() == status::permission_denied ? refused_why(kWhyPath) : missing(root, dir.error());
    if constexpr (io::kHasHiddenFlag) {
      if (fresh) (void)io::set_hidden(io::join_path(root.path, kTrashFolder), true);
    }
    for (int n = 1; n <= backup::kMaxNumbered; ++n) {
      const std::string candidate = backup::numbered(name, n);
      auto renamed = io::rename_no_replace(src_path, io::join_path(*dir, candidate));
      // Not on the trash's volume (a drive mounted inside the folder): never copied away.
      if (!renamed) return {end_code::error, {}};
      if (*renamed == io::rename_outcome::renamed) {
        json::writer w;
        w.begin_object().key("trash").string(in_trash + "/" + candidate).end_object();
        return {end_code::ok, w.take()};
      }
    }
    return refused_why(kWhyExists);
  }


  // #832 S3: a delete undone. `r.rel` is the delete's "trash" answer, beneath the folder's
  // trash; back to `r.to_rel` by a rename on that volume, never replacing what is there now.
  answer restore_entry(const open_request& r, const root_config& root) {
    const std::string in_trash = std::string(kTrashFolder) + "/" + r.rel;
    auto src = io::stat_beneath(root.path, in_trash);
    if (!src) return missing(root, src.error());
    // A file only: a whole day, or a folder deleted whole, is its owner's to sort out on the host.
    if (src->is_directory) return refused_why(kWhyPath);
    const std::string src_path = path_of(root, in_trash);
    const std::string dst_path = path_of(root, r.to_rel);
    claims held{book_, {}};
    if (!held.take(src_path) || !held.take(dst_path)) return refused_why(kWhyBusy);
    const auto [to_dir, to_name] = split_rel(r.to_rel);
    (void)to_name;
    if (!to_dir.empty()) {
      auto dir = io::make_directories_beneath(root.path, to_dir);
      if (!dir) return dir.error() == status::permission_denied ? refused_why(kWhyPath) : missing(root, dir.error());
    }
    auto renamed = io::rename_no_replace(src_path, dst_path);
    if (!renamed) return {end_code::error, {}};
    if (*renamed != io::rename_outcome::renamed) return refused_why(kWhyExists);
    json::writer w;
    w.begin_object().key("name").string(r.to_rel).end_object();
    return {end_code::ok, w.take()};
  }

  // Flush, hash what is on disk, rename into place without replacing anything (serve_backup.h).
  std::pair<end_code, std::string> commit(write_stream& w) {
    if (!w.closed) {
      const bool flushed = w.out.flush_durable().has_value();
      const bool closed = w.out.close().has_value();
      w.closed = true;
      if (!flushed || !closed) return {end_code::error, {}};
    }
    backup::commit_result done;
    {
      const auto folder = book_->lock_folder(w.dir);
      done = backup::commit_part(w.dir, w.name, w.part, w.size, w.hash, w.meta, book_);
    }
    if (done.freed != 0) book_->removed(w.root.id, done.freed);
    if (done.k == backup::commit_result::kind::placed && w.size < backup::book::kMinFileCost) {
      book_->added(w.root.id, backup::book::kMinFileCost - w.size);
    }
    using kind = backup::commit_result::kind;
    // The photo's own time, not the day it was backed up: what a file manager dates it by.
    // A volume that keeps no such time still has the photo, so a failure is not the write's:
    // it is said (the answer's "stamped"), kept, and tried again (who_has, issue #817).
    bool stamped = true;
    if (!w.meta && (done.k == kind::placed || done.k == kind::existing)) {
      const std::string rel = rel_in(w.rel_dir, done.name);
      if (w.taken != kNoTime) stamped = book_->who.stamp_file(w.root, rel, w.taken);
      if (!w.asset.empty()) book_->who.delivered(w.root, {w.asset, w.name}, rel, w.size, w.hash, device_, own_label());
      (void)book_->who.retry_stamps(w.root);
    }
    switch (done.k) {
      case kind::placed: return {end_code::ok, name_json(w.rel_dir, done.name, false, stamped)};
      case kind::existing: return {end_code::ok, name_json(w.rel_dir, done.name, true, stamped)};
      case kind::bad_hash: return {end_code::error, why_json(kWhyHash)};
      case kind::failed: break;
    }
    return {end_code::error, {}};
  }

  static std::string done_json(std::uint64_t sent) {
    json::writer w;
    w.begin_object().key("sent").integer(static_cast<std::int64_t>(sent)).end_object();
    return w.take();
  }

  // One chunk of `s`. False ends the session.
  bool step(stream& s, std::vector<std::uint8_t>& buf) {
    if ((s.kind == op::convert || s.kind == op::thumb) && s.has_end) {
      {
        std::lock_guard lock(m_);
        s.end_sent = true;
      }
      return send_end(s.id, s.end, s.end_json);
    }
    if (s.kind == op::read_range || s.kind == op::convert || s.kind == op::thumb) {
      const std::size_t chunk = s.bulk ? kBulkChunk : kInteractiveChunk;
      std::size_t want = 0;
      {
        std::lock_guard lock(m_);
        want = static_cast<std::size_t>(std::min<std::uint64_t>({chunk, s.credit, s.remaining}));
      }
      auto got = s.reader.read_at(s.at, std::span<std::uint8_t>(buf).subspan(kDataHeaderBytes, want));
      if (!got) {
        { std::lock_guard lock(m_); s.remaining = 0; }
        return send_end(s.id, end_code::error);
      }
      if (*got == 0) {
        // The file got shorter under it: what was sent is what there was.
        { std::lock_guard lock(m_); s.remaining = 0; }
        return send_end(s.id, end_code::ok, done_json(s.sent));
      }
      put_data_header(std::span<std::uint8_t, kDataHeaderBytes>(buf.data(), kDataHeaderBytes), s.id, s.at);
      if (!send_(msg::stream_data, std::span<const std::uint8_t>(buf).first(kDataHeaderBytes + *got))) return false;
      if (read_ctr_) read_ctr_->fetch_add(*got, std::memory_order_relaxed);
      std::uint64_t left = 0;
      {
        std::lock_guard lock(m_);
        s.credit -= static_cast<std::uint32_t>(*got);
        s.at += *got;
        s.sent += *got;
        s.remaining -= *got;
        left = s.remaining;
      }
      if (left == 0) return send_end(s.id, end_code::ok, done_json(s.sent));
      return true;
    }
    // list: its bytes, as NDJSON, then its end.
    std::size_t want = 0;
    {
      std::lock_guard lock(m_);
      want = std::min<std::size_t>({kInteractiveChunk, s.credit, s.body.size() - s.body_at});
    }
    put_data_header(std::span<std::uint8_t, kDataHeaderBytes>(buf.data(), kDataHeaderBytes), s.id, s.body_at);
    std::memcpy(buf.data() + kDataHeaderBytes, s.body.data() + s.body_at, want);
    if (!send_(msg::stream_data, std::span<const std::uint8_t>(buf).first(kDataHeaderBytes + want))) return false;
    std::size_t done = 0;
    {
      std::lock_guard lock(m_);
      s.credit -= static_cast<std::uint32_t>(want);
      s.body_at += want;
      done = s.body.size() - s.body_at;
    }
    if (done == 0) {
      json::writer w;
      w.begin_object()
          .key("count")
          .integer(static_cast<std::int64_t>(s.count))
          .key("truncated")
          .boolean(s.truncated)
          .end_object();
      return send_end(s.id, end_code::ok, w.str());
    }
    return true;
  }

  send_fn send_;
  config_fn cfg_;
  std::function<bool(const root_config&)> root_present_;
  converter_fn converter_;
  thumbs_fn thumbs_;
  std::shared_ptr<convert_inbox> inbox_ = std::make_shared<convert_inbox>();
  const std::uint32_t ops_;
  admin_fn admin_;
  upgrade_fn upgrade_;
  std::mutex m_;
  std::condition_variable cv_;
  bool stopping_ = false;                         // under m_
  std::deque<open_request> opens_;                // under m_
  std::vector<std::unique_ptr<stream>> streams_;  // under m_; stream credit, busy, cancelled, at, remaining too
  std::size_t cursor_ = 0;                        // under m_
  std::uint32_t opening_ = 0;                     // under m_: the id open() is working on (ids are never 0)
  std::uint32_t opening_credit_ = 0;              // under m_
  bool opening_cancelled_ = false;                // under m_
  int since_bulk_ = 0;                            // under m_
  backup::book* book_ = nullptr;
  const std::array<std::uint8_t, 32> device_;
  const std::string device_id_;
  const write_fn may_write_;
  std::mutex wm_;
  std::map<std::uint32_t, std::shared_ptr<write_stream>> writes_;  // under wm_
  std::mutex cm_;
  std::condition_variable ccv_;
  std::deque<std::function<void()>> jobs_;             // under cm_
  bool commit_stop_ = false;                           // under cm_
  std::thread committer_;                              // started under cm_
  std::atomic<std::size_t> live_writes_{0};            // opened and not yet closed or committed
  std::atomic<std::size_t> live_changes_{0};           // changes queued or running on the worker
  std::atomic<bool> changes_stop_{false};
  bool copy_moves_ = false;                            // the tests: a move between folders copies
  std::function<void()> during_copy_;                  // the tests: before each file a move copies
  config_fn all_cfg_;                                  // every named folder, not only this device's
  albums_fn albums_;
  album_file_fn album_file_;

 public:
  // The tests (server::options::copy_moves): every move between two folders takes the copy
  // path, as one across volumes does.
  void set_copy_moves(bool on) { copy_moves_ = on; }
  void set_during_copy(std::function<void()> fn) { during_copy_ = std::move(fn); }
  // Every named folder (a scoped device's view leaves some out), for the nested-folder check.
  void set_all_config(config_fn fn) { all_cfg_ = std::move(fn); }
  // Albums (docs/plans/albums.md §3): this session's sync, and whether a file outside its folders
  // is one its albums hold (a guest scoped to albums).
  void set_albums(albums_fn sync, album_file_fn file) {
    albums_ = std::move(sync);
    album_file_ = std::move(file);
  }
};

}  // namespace

void drive_requests(const config& cfg, std::uint32_t ops, std::span<const std::uint8_t> input) {
  const auto held = std::make_shared<const config>(cfg);
  session_state s([](msg, std::span<const std::uint8_t>) { return true; }, [&held] { return held; }, ops);
  std::thread pump([&s] { s.pump(); });
  message m;
  while (input.size() >= 3) {
    m.type = static_cast<msg>(input[0]);
    const std::size_t len = std::min<std::size_t>(static_cast<std::size_t>(input[1]) | static_cast<std::size_t>(input[2]) << 8,
                                                  input.size() - 3);
    m.body.assign(input.begin() + 3, input.begin() + 3 + static_cast<std::ptrdiff_t>(len));
    input = input.subspan(3 + len);
    if (!s.on_message(m)) break;
  }
  s.settle();
  s.stop();
  pump.join();
}

void server::state::session(conn& c, std::optional<message> first_message) {
  channel& ch = *c.ch;
  message m;
  // The first message after ident: what the client can do (already read for
  // a device with a limit).
  bool first = true;
  if (first_message) {
    m = std::move(*first_message);
  } else {
    first = ch.receive(m, kServeHelloMs).has_value();
  }
  // An unlimited phone that scans again: it is told so and goes on, unlimited
  // (a guest code never limits it). A code it carries is spent here, so that
  // code can pair nothing else.
  if (first && m.type == msg::serve_pair) {
    if (const auto p = parse_pair(m.text())) (void)take_code(p->code);
    if (!ch.send(msg::serve_paired, std::string_view("{}"))) return;
    first = ch.receive(m, kServeHelloMs).has_value();
  }
  if (!first || m.type != msg::serve_hello) {
    (void)ch.cancel(kCancelWaitMs, "protocol");
    return;
  }
  const auto hello = parse_hello(m.text());
  std::uint32_t ops = 0;
  std::uint32_t version = kVersion;
  if (hello) {
    version = std::clamp(hello->version, kMinVersion, kVersion);
    if (hello->min_version <= kVersion && hello->version >= kMinVersion) {
      // A direct path is offered only to a phone that came in through the relay.
      // (A punched one is direct already: not offered again.) Writes (phone
      // backup) to any device but the owner's session; each folder asks its grant.
      const bool punched = c.source.starts_with("punch:");
      // Admin from another paired device (remote-admin.md): offered to one paired for good
      // (no end, every folder, not a guest), and behind the owner's passphrase: until its
      // session unlocks, admin() answers it nothing but the unlock steps.
      const bool may_admin = c.is_owner || may_admin_remotely(c);
      ops = hello->ops & (kAllOps | (c.is_owner ? 0 : kWriteOp | kWritesAtOnceOp | kChangeOps | kClaimsOp | kRestoreOp) | (may_admin ? kAdminOp : 0) |
                          (c.relayed && !punched && !lan_only ? kUpgradeOp : 0) |
                          (converter() ? kConvertOp : 0) | (albums.sync ? kAlbumsOp : 0) |
                          (thumbs_now() ? kThumbOp : 0));
    }
  }
  std::string extra = (ops & kAdminOp) != 0 ? owner_fields() : std::string();
  // Asked for admin and not given it: why, so the computer can say what to do (remote-admin.md).
  const char* admin_refused = nullptr;
  if (hello && ops != 0 && (hello->ops & kAdminOp) != 0 && (ops & kAdminOp) == 0 && !c.is_owner) {
    admin_refused = admin_refusal(c);
  }
  if (c.grant) {
    // A limited phone is told its limit, so it can say so, and say it ended even offline.
    json::writer w;
    w.begin_object().key("grant").begin_object().key("expires").integer(c.grant->expires);
    w.key("scoped").boolean(c.grant->roots.has_value()).end_object().end_object();
    const std::string g = w.take();
    extra = g.substr(1, g.size() - 2);
  }
  {
    // The device's role (kCapsRole; self-host-users-smb.md §9): "change" may write, make
    // folders, move and delete (kChangeOps) where root_info.writable says, "view" may not,
    // "admin" is the owner's session. Clients show their commands by it.
    const char* role = c.is_owner ? "admin" : (!c.grant || c.grant->backup) ? "change" : "view";
    json::writer w;
    w.begin_object().key(kCapsRole).string(role);
    if (admin_refused) w.key(kCapsAdminRefused).string(admin_refused);
    w.end_object();
    const std::string r = w.take();
    extra += (extra.empty() ? "" : ",") + r.substr(1, r.size() - 2);
  }
  if (!c.is_owner && c.via == server::usage_via::home) {
    // A computer at home is given its own share login (§12), once the step made its account as
    // its pairing says now: inside this encrypted session, to this device alone, never logged.
    std::vector<device_shares::desk> desks;
    if (device_shares::load(*store, desks)) {
      if (const auto* d = device_shares::find(desks, c.device); d && !d->gone) {
        const auto w_now = want_of(access_of(c.device, false));
        if (!device_shares::waiting(*d, w_now.role, w_now.folders)) {
          json::writer w;
          w.begin_object().key(kCapsShare).begin_object().key("user").string(d->account).key("password").string(d->password);
          w.end_object().end_object();
          std::string sh = w.take();
          extra += (extra.empty() ? "" : ",") + sh.substr(1, sh.size() - 2);
          sodium_memzero(sh.data(), sh.size());
        }
      }
    }
  }
  if (storage) {
    // Every session's, the owner's and a limited phone's alike: the health of the server's drives.
    if (const std::string word = storage(); is_storage_word(word)) {
      json::writer w;
      w.begin_object().key("storage").string(word).end_object();
      const std::string sw = w.take();
      extra += (extra.empty() ? "" : ",") + sw.substr(1, sw.size() - 2);
    }
  }
  if (const auto now = cfg(); now->phone_lock) {
    // Every paired session's: the owner asks phones to lock the app (kCapsLock), with the PIN's
    // verifier when the owner set one (kCapsLockPin). A phone keeps what it was last told, so a
    // phone kept offline still locks.
    json::writer w;
    w.begin_object().key(kCapsLock).boolean(true);
    if (now->phone_lock_pin) w.key(kCapsLockPin).raw(lock_pin::to_json(*now->phone_lock_pin));
    w.end_object();
    const std::string lw = w.take();
    extra += (extra.empty() ? "" : ",") + lw.substr(1, lw.size() - 2);
  }
  {
    // Every paired session's: where the service is now (kCapsAddresses), so a device paired
    // before a DuckDNS name, a relay or a new LAN address learns it without pairing again.
    const auto now = cfg();
    if (!now->local.empty() || !now->public_name.empty() || !now->relay.empty()) {
      json::writer w;
      w.begin_object().key(kCapsAddresses).begin_object();
      if (!now->local.empty()) w.key("local").string(now->local);
      if (!now->public_name.empty()) w.key("public").string(now->public_name);
      if (!now->relay.empty()) w.key("relay").string(now->relay);
      w.end_object().end_object();
      const std::string a = w.take();
      extra += (extra.empty() ? "" : ",") + a.substr(1, a.size() - 2);
    }
  }
  if (udp) {
    // Every paired session's: the port that takes sessions over UDP too (caps_msg::udp).
    extra += (extra.empty() ? "" : ",") + std::string("\"") + kCapsUdp + "\":" + std::to_string(udp->port());
  }
  if (!ch.send(msg::serve_caps, caps_json(version, ops, extra))) return;
  if (ops == 0) {
    // Nothing in common (one side too old). The answer said so.
    ch.flush(kCancelWaitMs);
    (void)ch.cancel(kCancelWaitMs, "versions");
    return;
  }
  session_state::admin_fn admin_handler;
  if ((ops & kAdminOp) != 0) admin_handler = [this, &c](std::string_view request) { return admin(c, request); };
  session_state::upgrade_fn upgrade_handler;
  if ((ops & kUpgradeOp) != 0) {
    upgrade_handler = [this, &c](std::uint32_t id, std::string_view request) { return upgrade(c, id, request); };
  }
  session_state s([&ch](msg type, std::span<const std::uint8_t> body) { return ch.send(type, body).has_value(); },
                  [this, g = c.grant] { return cfg_for(g); }, ops, std::move(admin_handler), std::move(upgrade_handler),
                  &book, c.device, [this, &c](const root_config& root) { return device_may_write(c, root); });
  s.set_root_present(root_present);
  s.set_converter([this] { return converter(); });
  s.set_thumbs([this] { return thumbs_now(); });
  s.set_copy_moves(copy_moves);
  s.set_during_copy(during_copy);
  s.set_all_config([this] { return cfg(); });
  if (albums.sync) {
    // What this device sees (§5): the owner and unlimited devices all, and edit; a grant with
    // albums only those; one with folders and no albums none; any other limited one all, read-only.
    std::optional<std::set<std::string>> only;
    if (c.grant && c.grant->albums) only = std::set<std::string>(c.grant->albums->begin(), c.grant->albums->end());
    else if (c.grant && c.grant->roots) only = std::set<std::string>{};
    const bool edit = c.is_owner || !c.grant;
    session_state::album_file_fn file;
    if (only && !only->empty() && albums.allows) {
      file = [this, only](std::string_view root, std::string_view rel) { return albums.allows(*only, root, rel); };
    }
    s.set_albums([this, only, edit](std::int64_t since, std::string_view put) { return albums.sync(since, put, edit, only); },
                 std::move(file));
  }
  s.count_into(&c.bytes_read, &c.bytes_written);
  // Out of memory (a huge folder listed on a small NAS) ends this session, never the service.
  std::thread pump([&s, &ch] {
    try {
      s.pump();
    } catch (...) {
      ch.shutdown();
    }
  });
  try {
    for (;;) {
      if (auto r = ch.receive(m); !r) break;
      if (m.type == msg::cancel) break;
      if (!s.on_message(m)) {
        (void)ch.cancel(kCancelWaitMs, "protocol");
        break;
      }
    }
  } catch (...) {
  }
  s.stop();
  ch.shutdown();
  pump.join();
  s.stop();  // anything the pump registered while the first stop ran
  s.join_commits();
}

void server::state::release_pending(conn& c) {
  if (c.pending_released) return;
  c.pending_released = true;
  c.stage.store(3);
  if (c.udp) {
    pending_udp.fetch_sub(1);
    return;  // it was never in the per-address tables
  }
  pending.fetch_sub(1);
  std::lock_guard lock(source_m);
  for (const std::string* key : {&c.source, &c.block}) {
    if (key->empty()) continue;
    const auto it = in_flight.find(*key);
    if (it != in_flight.end() && --it->second <= 0) in_flight.erase(it);
  }
}

void server::state::run(conn* c) {
  try {
    serve_connection(c);
  } catch (...) {
    c->l->shutdown();
  }
  release_pending(*c);
  c->done.store(true);
}

void server::state::serve_connection(conn* c) {
  std::unique_ptr<channel> opened;
  {
    auto h = channel::read_library_hello(*c->l, clock::now() + std::chrono::milliseconds(kHelloMs));
    if (!h) {
      c->l->shutdown();
      n_hello.fetch_add(1);
      return;
    }
    c->hello_at = clock::now();
    int waiting = 0;
    (void)c->stage.compare_exchange_strong(waiting, 1);  // its hello is all here: the last to be evicted
    channel::options o;
    o.access_key = access_key;
    o.static_key = identity;
    // A claim: only from its own network, and the share is read only while
    // nobody owns the service, or (owned) for a hello the access key does not
    // open, so a phone's session never touches it. Owned, a claim is the
    // owner's own claiming again after its answer was lost; anyone else's
    // ends in the same silence as a wrong key.
    std::string claim_folder;
    bool claiming = false;
    if (claimable && !c->relayed && on_own_network(c->from) &&
        (!store->exists(kOwnerName) || !channel::hello_opens_under(*h, access_key, identity))) {
      for (const auto& [key, folder] : claim_tokens()) {
        if (channel::hello_opens_under(*h, key, identity)) {
          o.access_key = key;
          claim_folder = folder;
          claiming = true;
          break;
        }
      }
    }
    o.fresh_first = [this](std::span<const std::uint8_t> first) { return fresh(first); };
    auto ch = channel::open_library_server(c->l, std::move(*h), "0000000000000000", service_name, o);
    release_pending(*c);
    if (ch) c->l->peer_proven();  // it answered the server's half of the handshake: not spoofed
    if (!ch) {
      if (ch.error() == status::permission_denied) n_key.fetch_add(1);
      c->l->shutdown();
      return;
    }
    if (claiming) {
      run_claim(*c, std::move(*ch), claim_folder);
      return;
    }
    opened = std::move(*ch);
  }
  const auto peer = opened->peer_key();
  const auto owner_key = peer ? owner() : std::nullopt;
  c->is_owner = peer && owner_key && *owner_key == *peer;
  if (!peer) {
    n_unpaired.fetch_add(1);
    (void)opened->cancel(kCancelWaitMs, "not-paired");
    return;
  }
  // Through a device's waiter: that device and no other (not its owner, not
  // a holder of the access key using another phone's waiter).
  if (c->relayed && *peer != c->relay_device) {
    n_unpaired.fetch_add(1);
    (void)opened->cancel(kCancelWaitMs, "not-paired");
    return;
  }
  // An unlimited device goes straight on; anyone else's first word decides
  // (docs/plans/nas-owner-and-guests.md §5.2): a code is redeemed, even by a
  // guest whose time is up (re-inviting it); otherwise only a live grant
  // goes on, with its hello.
  std::optional<message> hello;
  if (!c->is_owner) {
    auto acc = access_of(*peer);
    if (acc.a != access::full) {
      message m;
      if (!opened->receive(m, kServeHelloMs)) {
        n_unpaired.fetch_add(1);
        (void)opened->cancel(kCancelWaitMs, "not-paired");
        return;
      }
      if (m.type == msg::serve_pair) {
        const auto r = redeem(*opened, *peer, m, acc.a == access::live);
        if (r == redeemed::refused) {
          n_unpaired.fetch_add(1);
          (void)opened->cancel(kCancelWaitMs, "not-paired");  // says nothing new after a bad code's own reason
          return;
        }
        if (r == redeemed::bad_code_live && !opened->send(msg::serve_paired, std::string_view("{}"))) return;
        acc = access_of(*peer);
        if (acc.a != access::full && acc.a != access::live) {
          (void)opened->cancel(kCancelWaitMs, "error");
          return;
        }
      } else if (acc.a == access::live) {
        hello = std::move(m);
      } else {
        if (acc.a == access::expired) {
          n_expired.fetch_add(1);
          (void)opened->cancel(kCancelWaitMs, "expired");
        } else {
          n_unpaired.fetch_add(1);
          (void)opened->cancel(kCancelWaitMs, "not-paired");
        }
        return;
      }
    }
    c->grant = acc.a == access::live ? acc.g : std::nullopt;
  }
  const int before = sessions.fetch_add(1);
  int before_here = 0;
  {
    std::lock_guard lock(device_sessions_m);
    before_here = device_sessions[*peer]++;
  }
  // Both held to the end of this function, however it ends.
  struct slot {
    server::state& st;
    std::array<std::uint8_t, 32> device;
    bool holding = true;
    void release() {
      if (!holding) return;
      holding = false;
      st.sessions.fetch_sub(1);
      std::lock_guard lock(st.device_sessions_m);
      if (const auto it = st.device_sessions.find(device); it != st.device_sessions.end() && --it->second <= 0) {
        st.device_sessions.erase(it);
      }
    }
    ~slot() { release(); }
  } held{*this, *peer};
  if (before >= max_sessions || before_here >= max_per_device) {
    // Given back before the refusal goes out: saying "busy" waits up to kCancelWaitMs, and a
    // connection turned away must not take another's place meanwhile.
    held.release();
    (void)opened->cancel(kCancelWaitMs, "busy");
    return;
  }
  {
    std::lock_guard lock(c->m);
    c->ch = std::move(opened);
    c->device = *peer;
    c->has_device = true;
    c->since_unix = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count();
    c->via = c->relayed ? server::usage_via::relay
             : (!c->source.starts_with("punch:") && on_own_network(c->from)) ? server::usage_via::home
                                                                              : server::usage_via::internet;
  }
  n_sessions.fetch_add(1);
  if (c->source.starts_with("punch:")) n_punched.fetch_add(1);  // moved: counted once its session is up
  if (c->udp) n_udp.fetch_add(1);
  session(*c, std::move(hello));
  {
    std::lock_guard lock(c->m);
    c->has_device = false;
  }
}

void server::state::reap() {
  std::vector<std::shared_ptr<conn>> gone;
  {
    std::lock_guard lock(conns_m);
    for (auto it = conns.begin(); it != conns.end();) {
      if ((*it)->done.load()) {
        // "Tray": its bytes are final (its session ended); kept per device in the
        // same step as it leaves the list, so usage() never sees it in neither.
        const conn& c = **it;
        const auto r = c.bytes_read.load(std::memory_order_relaxed);
        const auto w = c.bytes_written.load(std::memory_order_relaxed);
        if ((r != 0 || w != 0) && !c.is_owner) {
          auto& t = ended_usage[c.device];
          t.first += r;
          t.second += w;
        }
        gone.push_back(std::move(*it));
        it = conns.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& c : gone) {
    if (c->t.joinable()) c->t.join();
  }
}

bool server::state::take_token(clock::time_point now) noexcept {
  const double elapsed = std::chrono::duration<double>(now - tokens_at).count();
  tokens_at = now;
  tokens = std::min(kGlobalBurst, tokens + elapsed * kGlobalPerSecond);
  if (tokens < 1.0) return false;
  tokens -= 1.0;
  return true;
}

bool server::state::evict_oldest_hello(clock::time_point now) {
  std::lock_guard lock(conns_m);
  const auto evict = [&](conn& c, int from) {
    int expected = from;
    if (!c.stage.compare_exchange_strong(expected, 2)) return false;
    c.l->shutdown();  // its thread leaves the read and gives the slot back
    n_evicted.fetch_add(1);
    return true;
  };
  // A UDP one is never taken: it holds no TCP slot, so taking it makes no room.
  for (auto& c : conns) {  // in the order they arrived
    if (now - c->born < kMinHelloAge) break;  // and everything after it is younger
    if (!c->udp && evict(*c, 0)) return true;
  }
  // Nothing silent to take: a handshake that holds the key but has stalled
  // (a revoked phone, a recording). Its reply went out at least this long ago.
  for (auto& c : conns) {
    if (!c->udp && c->stage.load() == 1 && now - c->hello_at >= kMinReplyAge && evict(*c, 1)) return true;
  }
  return false;
}

void server::state::accept_loop() {
  while (!stopping.load()) {
    net::address from;
    auto accepted = listen->accept_from(kAcceptPollMs, from);
    reap();
    if (!accepted) {
      if (accepted.error() == status::cancelled) return;
      // Out of descriptors, say: not a loop at full speed.
      if (accepted.error() != status::timeout) std::this_thread::sleep_for(std::chrono::milliseconds(100));
      continue;
    }
    n_accepted.fetch_add(1);
    admit(std::move(*accepted), source_of(from), block_of(from), from, false);
  }
}

void server::state::admit(std::unique_ptr<link> accepted, const std::string& source, const std::string& block,
                          const net::address& from, bool relayed, const std::array<std::uint8_t, 32>& relay_device,
                          bool over_udp) {
  {
    // The global bucket and the eviction were the listener's alone; relayed
    // connections come in on the waiters' threads too.
    std::lock_guard admitting(admit_m);
    const auto now = clock::now();
    bool room = true;
    if (over_udp) {
      // Its source may be spoofed: none of TCP's budget is spent on it (pending_udp).
      room = pending_udp.load() < max_pending_udp;
    } else {
      {
        // The coarser bucket first: a block over its limit never reaches the
        // per-address table, so it cannot push other addresses out of it.
        std::lock_guard lock(source_m);
        if (!block.empty()) {
          const auto at_block = in_flight.find(block);
          room = at_block == in_flight.end() || at_block->second < per_block_pending;
        }
        if (room) {
          const auto at_source = in_flight.find(source);
          room = at_source == in_flight.end() || at_source->second < per_source_pending;
        }
      }
      // The block is charged only once the address has passed, so one address
      // over its limit does not spend its neighbours' budget.
      room = room && block_limits.has_room(block, now) && limits.allow(source, now) && block_limits.allow(block, now) &&
             pending.load() < 2 * max_pending;
      // The desktop's nearby service: this network only, and silently.
      if (room && lan_only && (relayed || !on_own_network(from))) room = false;
      // The global budget is last, and only for a connection that gets in, so
      // what the per-address limits drop never spends it. Full: the oldest
      // connection still saying nothing makes way (from kMinHelloAge), else
      // the oldest handshake waiting past kMinReplyAge.
      if (room && !take_token(now)) room = false;
      if (room && pending.load() >= max_pending && !evict_oldest_hello(now)) {
        tokens = std::min(kGlobalBurst, tokens + 1.0);  // it did not get in
        room = false;
      }
    }
    if (!room) {
      n_over.fetch_add(1);
      return;  // destroying the link closes it; nothing is said
    }
    auto c = std::make_shared<conn>();
    c->l = std::shared_ptr<link>(std::move(accepted));
    c->relayed = relayed;
    c->relay_device = relay_device;
    c->udp = over_udp;
    c->source = source;
    c->block = block;
    c->from = from;
    if (over_udp) {
      pending_udp.fetch_add(1);
    } else {
      pending.fetch_add(1);
      std::lock_guard lock(source_m);
      ++in_flight[source];
      if (!block.empty()) ++in_flight[block];
    }
    {
      std::lock_guard lock(conns_m);
      conns.push_back(c);
    }
    conn* raw = c.get();
    try {
      raw->t = std::thread([this, raw] { run(raw); });
    } catch (...) {
      // No thread to be had: this connection goes, the service stays.
      c->l->shutdown();
      release_pending(*raw);
      c->done.store(true);
    }
  }
}

std::vector<std::pair<std::array<std::uint8_t, 32>, std::string>> server::state::claim_tokens() const {
  std::vector<std::pair<std::array<std::uint8_t, 32>, std::string>> out;
  const auto now = cfg();
  for (const root_config& r : now->roots) {
    io::file_reader f;
    if (!f.open_beneath(r.path, kClaimTokenFile)) continue;
    if (f.size() < 64 || f.size() > 66) continue;
    std::array<std::uint8_t, 66> buf;
    auto got = f.read_at(0, std::span<std::uint8_t>(buf).first(static_cast<std::size_t>(f.size())));
    if (!got || *got < 64) continue;
    const std::string_view token(reinterpret_cast<const char*>(buf.data()), 64);
    if (!lower_hex(token, 64)) continue;
    out.emplace_back(claim_key(token), r.path);
  }
  return out;
}

bool server::state::publish_config(config next) {
  if (save_config && !save_config(next)) return false;
  auto made = std::make_shared<const config>(std::move(next));
  std::lock_guard lock(cfg_m);
  cfg_now = std::move(made);
  return true;
}

// ---- the owner's passphrase -----------------------------------------------------------------

namespace {

std::string hex_of(std::span<const std::uint8_t> b) {
  std::string out(b.size() * 2, '0');
  sodium_bin2hex(out.data(), out.size() + 1, b.data(), b.size());
  return out;
}

template <std::size_t N>
std::optional<std::array<std::uint8_t, N>> from_hex(const std::string* s) {
  if (!s || s->size() != N * 2) return std::nullopt;
  std::array<std::uint8_t, N> out{};
  std::size_t len = 0;
  if (sodium_hex2bin(out.data(), out.size(), s->data(), s->size(), nullptr, &len, nullptr) != 0 || len != N) return std::nullopt;
  return out;
}

std::pair<end_code, std::string> refusal_json(std::string_view why, std::int64_t until = 0) {
  json::writer w;
  w.begin_object().key("why").string(why);
  if (until > 0) w.key("until").integer(until);
  w.end_object();
  return {end_code::refused, w.take()};
}

// The salt, the cost and a nonce: what a client needs to sign.
void challenge_fields(json::writer& w, const owner::verifier& v, const owner::key32& nonce) {
  w.key("salt").string(hex_of(v.salt));
  w.key("ops").integer(static_cast<std::int64_t>(v.ops));
  w.key("mem").integer(static_cast<std::int64_t>(v.mem));
  w.key("nonce").string(hex_of(nonce));
}

// {"salt","ops","mem","pk"}: a verifier a client made, checked before it is kept.
std::optional<owner::verifier> parse_new_verifier(const json::value* v, std::int64_t now) {
  if (!v || v->k != json::kind::object) return std::nullopt;
  const auto ops = v->integer("ops");
  const auto mem = v->integer("mem");
  const auto salt = from_hex<owner::kSaltBytes>(v->str("salt"));
  const auto pk = from_hex<32>(v->str("pk"));
  if (!ops || !mem || *ops <= 0 || *mem <= 0 || !salt || !pk) return std::nullopt;
  if (!owner::sane_cost(static_cast<std::uint64_t>(*ops), static_cast<std::uint64_t>(*mem))) return std::nullopt;
  owner::verifier out;
  out.ops = static_cast<std::uint64_t>(*ops);
  out.mem = static_cast<std::uint64_t>(*mem);
  out.salt = *salt;
  out.pk = *pk;
  out.set = now;
  return out;
}

const char* stored_name(owner::stored s) {
  return s == owner::stored::set ? "set" : s == owner::stored::none ? "none" : "broken";
}

}  // namespace

std::int64_t server::state::locked_until(which_counter which) {
  std::lock_guard lock(pass_m);
  const auto t = now();
  const auto l = owner::load_lockout(*store, t);
  const owner::counter& c = which == claim_counter ? l.claim : l.owner;
  return c.locked(t) ? c.until : 0;
}

bool server::state::answer(which_counter which, const owner::verifier& v, const owner::signature& sig, const channel& ch,
                           const owner::key32& nonce, std::string& why, std::int64_t& until) {
  const auto peer = ch.peer_key();
  if (!peer) {
    why = "passphrase";
    return false;
  }
  std::lock_guard lock(pass_m);
  owner::verifier current;
  if (owner::load(*store, current) != owner::stored::set || current.pk != v.pk || current.set != v.set) {
    why = "passphrase-changed";
    return false;
  }
  const auto t = now();
  auto l = owner::load_lockout(*store, t);
  owner::counter& c = which == claim_counter ? l.claim : l.owner;
  if (c.locked(t)) {
    why = "locked-out";
    until = c.until;
    return false;
  }
  // Wrong answers are spaced out; a right one never waits (the Mac unlocking
  // a fresh session right after another must not be told to slow down).
  const auto at = steady();
  if (last_answer[which] != clock::time_point{} && at - last_answer[which] < min_answer_gap) {
    why = "slow-down";
    return false;
  }
  // Counted as a miss before it is checked: a store that cannot be written
  // must never mean guesses that are never counted.
  c.miss(t);
  if (!owner::save_lockout(*store, l)) {
    why = "error";
    return false;
  }
  if (owner::check(current, sig, std::span<const std::uint8_t, owner::kBindingBytes>(ch.handshake_hash()), nonce,
                   identity_public, *peer)) {
    c.success();
    (void)owner::save_lockout(*store, l);  // if this fails the miss stays counted: never in the guesser's favour
    return true;
  }
  n_wrong_pass.fetch_add(1);
  last_answer[which] = at;
  why = c.locked(t) ? "locked-out" : "passphrase";
  until = c.locked(t) ? c.until : 0;
  return false;
}

std::optional<std::pair<end_code, std::string>> server::state::needs_unlock(conn& c) {
  owner::verifier v;
  switch (owner::load(*store, v)) {
    case owner::stored::none:
      return std::nullopt;  // none set yet: as before this existed (call C4)
    case owner::stored::unreadable:
      return std::pair<end_code, std::string>{end_code::error, {}};
    case owner::stored::set:
      break;
  }
  if (c.unlocked_until > steady() && c.unlocked_pk == v.pk && c.unlocked_set == v.set) return std::nullopt;
  return refusal_json("needs-unlock");
}

const char* server::state::admin_refusal(const conn& c) {
  // A computer (paired as a desktop: device_shares lists it), paired for good: no end, every
  // folder, not by a guest code. Never a phone: a phone is never told the salt, so a lost one
  // gives nothing to guess against. The owner's session is not this.
  // The reasons name only what the device was already told of its own pairing (its grant in the
  // caps) or could learn by asking (a phone is never offered this): nothing about anyone else.
  if (c.is_owner) return "not-computer";
  if (c.grant && c.grant->guest) return "guest";
  if (c.grant && (c.grant->expires != 0 || c.grant->roots.has_value())) return "limited";
  std::vector<device_shares::desk> desks;
  if (!device_shares::load(*store, desks)) return "not-computer";
  const auto* d = device_shares::find(desks, c.device);
  return d && !d->gone ? nullptr : "not-computer";
}

void server::state::note_remote_unlock(conn& c) {
  n_remote_unlocks.fetch_add(1);
  c.remote_admin_until_ms.store(
      std::chrono::duration_cast<std::chrono::milliseconds>(c.unlocked_until.time_since_epoch()).count());
}

bool server::state::remote_admin_now(const std::array<std::uint8_t, 32>& key) {
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(steady().time_since_epoch()).count();
  std::lock_guard all(conns_m);
  for (const auto& o : conns) {
    if (o->is_owner || o->done.load() || o->remote_admin_until_ms.load() <= now_ms) continue;
    std::lock_guard lock(o->m);
    if (o->has_device && o->device == key) return true;
  }
  return false;
}

device_shares::want server::state::want_of(const device_access& acc) const {
  return device_shares::want_of(acc.a == access::full ? nullptr : (acc.g ? &*acc.g : nullptr), cfg()->roots);
}

void server::state::note_desk(const std::array<std::uint8_t, 32>& key, bool paired) {
  std::lock_guard lock(devices_m);
  std::unique_ptr<net::instance_lock> held;
  if (!may_change_devices(held)) return;
  std::vector<device_shares::desk> list;
  if (!device_shares::load(*store, list)) return;  // unreadable: never replaced
  const bool changed = paired ? device_shares::add(list, key) : device_shares::remove(list, key);
  if (changed) (void)device_shares::save(*store, list);
}

std::string server::state::desk_word(const std::array<std::uint8_t, 32>& key, const device_access& acc) {
  std::vector<device_shares::desk> list;
  if (!device_shares::load(*store, list)) return {};
  const auto* d = device_shares::find(list, key);
  if (!d || d->gone) return {};
  // Timed access that ended: an account the step made waits to be taken away (the computer still
  // has its password); one never made has nothing to wait for until the access is extended.
  if (acc.g && acc.g->expired(now())) return d->applied != 0 ? "waiting" : "ended";
  const auto w = want_of(acc);
  return device_shares::waiting(*d, w.role, w.folders) ? "waiting" : "ready";
}

std::int64_t server::state::shares_leaving() {
  std::vector<device_shares::desk> list;
  if (!device_shares::load(*store, list)) return 0;
  const auto unlimited = known::load(*store);
  std::vector<grants::grant> limited;
  (void)grants::load(*store, limited);
  std::int64_t n = 0;
  for (const auto& d : list) {
    if (d.applied == 0) continue;
    const bool paired = std::any_of(unlimited.begin(), unlimited.end(), [&](const auto& u) { return u.key == d.key; }) ||
                        std::any_of(limited.begin(), limited.end(), [&](const auto& g) { return g.key == d.key; });
    if (d.gone || !paired) ++n;
  }
  return n;
}

std::string server::state::owner_fields() {
  owner::verifier v;
  const auto s = owner::load(*store, v);
  json::writer w;
  w.begin_object().key("features").begin_array().string(kFeaturePassphrase).string(kFeatureRelay).string(kFeatureBackup).string(kFeatureUsers);
  w.string(kFeatureAddresses).string(kFeaturePhoneLock).string(kFeatureTrash);
  if (vpn_offered) w.string(kFeatureVpn);
  w.end_array();
  w.key("relay").string(cfg()->relay);  // the address only: the key never leaves the store
  w.key("passphrase").string(stored_name(s)).end_object();
  std::string out = w.take();
  return out.substr(1, out.size() - 2);
}

void server::state::run_claim(conn& c, std::unique_ptr<channel> ch, const std::string& folder) {
  message m;
  const auto peer = ch->peer_key();
  if (!peer || !ch->receive(m, kServeHelloMs) || m.type != msg::serve_claim) {
    (void)ch->cancel(kCancelWaitMs, "protocol");
    return;
  }
  (void)c;
  // A desktop that can take the passphrase step says so; one from before it
  // does not, and claims as it always did while no passphrase is set.
  bool speaks_passphrase = false;
  if (const auto first = json::parse(m.text(), 2)) speaks_passphrase = first->integer("passphrase") == 1;
  // Owned and not its owner: closed with no reason given, before any
  // challenge, so this ends as a refusal and never as "it may have gone
  // through". The caller can still tell this from a challenge (unowned) or a
  // failed handshake (no token), but only a caller that can read the token on
  // the share gets this far: reading it is enough to learn whether the
  // service is owned (claiming still needs the write proof).
  if (store->exists(kOwnerName)) {
    const auto held = owner();
    if (!held || *held != *peer) {
      ch->shutdown();
      return;
    }
  }
  // The token proves this desktop can read the share; anyone with a read-only
  // account could. Now it must write: a nonce of ours, into the same folder.
  std::array<std::uint8_t, 32> nonce_bytes{};
  randombytes_buf(nonce_bytes.data(), nonce_bytes.size());
  const std::string nonce = key_hex(nonce_bytes);
  {
    json::writer w;
    w.begin_object().key("nonce").string(nonce).end_object();
    if (!ch->send(msg::serve_claim_check, w.str()) || !ch->receive(m, kClaimProofMs) || m.type != msg::serve_claim) {
      (void)ch->cancel(kCancelWaitMs, "protocol");
      return;
    }
    io::file_reader f;
    std::array<std::uint8_t, 64> got{};
    bool proven = f.open_beneath(folder, kClaimProofFile) && f.size() >= got.size() && f.size() <= got.size() + 2;
    if (proven) {
      auto n = f.read_at(0, got);
      proven = n && *n == got.size() && sodium_memcmp(got.data(), nonce.data(), got.size()) == 0;
    }
    if (!proven) {
      (void)ch->cancel(kCancelWaitMs, "not-written");
      return;
    }
  }
  // Only now, past the write proof, is anything said about a passphrase
  // (docs/plans/nas-owner-and-guests.md §3.3): a reader of the share learns
  // nothing about it. The owner's own re-claim is counted on the owner's
  // counter, so guesses at claims cannot lock it out.
  // Owned since the top of this function (another desktop got there while
  // this one wrote its proof): only that owner goes on, and only the owner's
  // own claim is counted on the owner's counter.
  which_counter counter = claim_counter;
  if (store->exists(kOwnerName)) {
    const auto held = owner();
    if (!held || *held != *peer) {
      ch->shutdown();
      return;
    }
    counter = owner_counter;
  }
  std::optional<owner::verifier> to_set;
  {
    owner::verifier v;
    const auto s = owner::load(*store, v);
    if (s == owner::stored::unreadable) {
      (void)ch->cancel(kCancelWaitMs, "error");
      return;
    }
    if (s == owner::stored::set) {
      if (!speaks_passphrase) {
        (void)ch->cancel(kCancelWaitMs, "passphrase");  // an older desktop: it must be updated
        return;
      }
      if (locked_until(counter) != 0) {
        (void)ch->cancel(kCancelWaitMs, "locked-out");
        return;
      }
      owner::key32 challenge{};
      randombytes_buf(challenge.data(), challenge.size());
      json::writer w;
      w.begin_object().key("passphrase").string("set");
      challenge_fields(w, v, challenge);
      w.end_object();
      if (!ch->send(msg::serve_claim_challenge, w.str()) || !ch->receive(m, kClaimAnswerMs) || m.type != msg::serve_claim) {
        (void)ch->cancel(kCancelWaitMs, "protocol");
        return;
      }
      const auto doc = json::parse(m.text(), 2);
      const auto sig = doc ? from_hex<64>(doc->str("sig")) : std::nullopt;
      std::string why;
      std::int64_t until = 0;
      if (!sig) {
        (void)ch->cancel(kCancelWaitMs, "protocol");
        return;
      }
      if (!answer(counter, v, *sig, *ch, challenge, why, until)) {
        (void)ch->cancel(kCancelWaitMs, why);
        return;
      }
    } else if (speaks_passphrase) {
      // None yet: the claim chooses it, and only its public key comes here.
      if (!ch->send(msg::serve_claim_challenge, std::string_view("{\"passphrase\":\"none\"}")) || !ch->receive(m, kClaimAnswerMs) ||
          m.type != msg::serve_claim) {
        (void)ch->cancel(kCancelWaitMs, "protocol");
        return;
      }
      const auto doc = json::parse(m.text(), 3);
      to_set = doc ? parse_new_verifier(doc->find("set"), now()) : std::nullopt;
      if (!to_set) {
        (void)ch->cancel(kCancelWaitMs, "protocol");
        return;
      }
    }
  }
  // Kept before the owner, so a service is never owned with the passphrase
  // its claim chose missing; never over one that is there (a racing claim
  // that set one first wins it, and this one loses below).
  // A passphrase that appeared meanwhile (the command line, or a racing
  // set_passphrase) is not this claim's: it fails rather than let the
  // desktop believe its own was kept.
  bool passphrase_taken = false;
  const auto keep_passphrase = [&]() -> bool {
    if (!to_set) return true;
    std::lock_guard pass(pass_m);
    owner::verifier there;
    if (owner::load(*store, there) != owner::stored::none) {
      passphrase_taken = true;
      return false;
    }
    return owner::save(*store, *to_set);
  };
  std::unique_lock lock(claim_m);
  // Two desktops at once: the first through this lock is the owner. The owner
  // claiming again (its first answer was lost) gets the same answer; nothing
  // changes.
  if (store->exists(kOwnerName)) {
    const auto held = owner();
    lock.unlock();
    if (!held || *held != *peer) {
      ch->shutdown();  // a racing claim lost: no reason given (see above for what the caller can tell)
      return;
    }
    if (!keep_passphrase()) {
      (void)ch->cancel(kCancelWaitMs, passphrase_taken ? "passphrase" : "error");
      return;
    }
    send_claimed(*ch);
    return;
  }
  const std::string catalogue = folder + "/" + kCatalogueFolder;
  config next = *cfg();
  if (std::none_of(next.roots.begin(), next.roots.end(), [&](const root_config& r) { return r.path == catalogue; }) &&
      next.roots.size() < kMaxRoots) {
    next.roots.push_back({new_root_id(), kCatalogueLabel, catalogue});
  }
  if (!keep_passphrase() || !publish_config(std::move(next))) {
    lock.unlock();
    (void)ch->cancel(kCancelWaitMs, passphrase_taken ? "passphrase" : "error");
    return;
  }
  if (!store->put(kOwnerName, *peer) || !owner()) {
    lock.unlock();
    (void)ch->cancel(kCancelWaitMs, "error");
    return;
  }
  lock.unlock();
  send_claimed(*ch);
}

void server::state::send_claimed(channel& ch) {
  std::vector<root_info> list;
  for (const auto& r : cfg()->roots) list.push_back({r.id, r.label});
  json::writer w;
  w.begin_object();
  w.key("access_key").string(key_hex(access_key));
  w.key("roots").raw(roots_json(list));
  w.end_object();
  (void)ch.send(msg::serve_claimed, w.str());
  ch.flush(kCancelWaitMs);
  (void)ch.cancel(kCancelWaitMs, "done");
}

bool server::state::add_device(const std::string& name, const std::array<std::uint8_t, 32>& key, bool& full) {
  return set_access(name, key, std::nullopt, full);
}

bool server::state::set_access(const std::string& name, const std::array<std::uint8_t, 32>& key,
                               const std::optional<grants::grant>& g, bool& full) {
  // Whatever happens below, the write path reads the lists afresh next time.
  struct forget_cached {
    state& s;
    ~forget_cached() { s.forget_write_access(); }
  } forget{*this};
  full = false;
  std::lock_guard lock(devices_m);
  std::unique_ptr<net::instance_lock> held;
  if (!may_change_devices(held)) return false;
  std::vector<known::device> devices;
  if (store->exists(known::kDevicesName)) {
    auto v = store->get(known::kDevicesName);
    if (!v) return false;  // a list that cannot be read is never replaced
    auto decoded = known::decode(*v);
    sodium_memzero(v->data(), v->size());
    if (!decoded) return false;
    devices = std::move(*decoded);
  }
  std::vector<grants::grant> limited;
  if (!grants::load(*store, limited)) return false;
  const auto t = now();
  (void)grants::prune(limited, t);
  const bool was_unlimited = std::any_of(devices.begin(), devices.end(), [&](const known::device& d) { return d.key == key; });
  const bool was_live = std::any_of(limited.begin(), limited.end(), [&](const grants::grant& x) { return x.key == key && !x.expired(t); });
  std::erase_if(devices, [&](const known::device& d) { return d.key == key; });
  std::erase_if(limited, [&](const grants::grant& x) { return x.key == key; });
  // Room for it, unless it is already one of the live ones (moving lists, or
  // renamed). An expired guest coming back is a new live one.
  const bool counted = was_unlimited || was_live;
  if (!counted && !grants::make_room(limited, devices.size(), t)) {
    full = true;
    return false;
  }
  if (g) {
    grants::grant next = *g;
    next.key = key;
    next.name = name;
    limited.push_back(std::move(next));
  } else {
    known::device d;
    d.name = name;
    d.key = key;
    devices.push_back(std::move(d));
  }
  // The list it goes to is written first, then the one it leaves, so it is
  // never, even for a moment, on neither (the watch would cut it). On both
  // for a moment, or after a failed second write, the grant wins (access_of,
  // cut_unpaired): never more access than either list gives.
  if (g) {
    if (!grants::save(*store, limited)) return false;
    if (!known::save(*store, devices)) return false;
  } else {
    if (!known::save(*store, devices) || known::load(*store).size() != devices.size()) return false;
    if (!grants::save(*store, limited)) return false;
  }
  return true;
}

server::state::device_access server::state::access_of(const std::array<std::uint8_t, 32>& key, bool retry) {
  const auto once = [&](const lists& l) {
    device_access out;
    // A grant wins over the paired list: a key on both (a move between them
    // half done) gets the limit, never more.
    if (!l.grants_ok) {
      out.a = access::unreadable;  // nobody gets in on a list that cannot be read; the paired list still can
    } else {
      for (const auto& g : l.limited) {
        if (g.key != key) continue;
        out.a = g.expired(now()) ? access::expired : access::live;
        out.g = g;
        return out;
      }
    }
    if (std::any_of(l.devices.begin(), l.devices.end(), [&](const known::device& d) { return d.key == key; })) {
      out.a = access::full;
      return out;
    }
    if (out.a != access::unreadable) out.a = access::none;
    return out;
  };
  auto out = once(read_lists());
  if (out.a == access::none && retry) {
    // The command line moves a device between the lists from another process:
    // a device on neither is read again before it is turned away.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    out = once(read_lists());
  }
  return out;
}

std::shared_ptr<const config> server::state::cfg_for(const std::optional<grants::grant>& g) const {
  auto all = cfg();
  if (!g || !g->roots) return all;
  auto mine = std::make_shared<config>(*all);
  std::erase_if(mine->roots, [&](const root_config& r) { return !g->allows(r.id, is_catalogue(r)); });
  return mine;
}

server::state::redeemed server::state::redeem(channel& ch, const std::array<std::uint8_t, 32>& peer, const message& m,
                                              bool live) {
  const auto p = parse_pair(m.text());
  // Taken and counted as redeeming under one lock, so the owner's devices
  // answer sees the code waiting or the phone saved, never neither.
  std::optional<grants::limit> gives = p ? take_code(p->code, true) : std::nullopt;  // counted by take_code
  // A code from `driftwire serve pair-code` (no desktop) is kept in the store
  // instead: unlimited in the old list, limited in its own. Spent under the
  // same locks as the lists (and the command line's file lock), so two
  // connections with one code cannot both read it before either spends it.
  if (p && !gives) {
    std::lock_guard lock(devices_m);
    std::unique_ptr<net::instance_lock> held;
    if (!may_change_devices(held)) {
      // The command line is changing the lists: not a bad code, try again.
      (void)ch.cancel(kCancelWaitMs, "busy");
      return redeemed::refused;
    }
    if (redeem_pair_code(*store, p->code, std::time(nullptr))) {
      gives = grants::limit{};
    } else {
      gives = grants::redeem_guest_code(*store, p->code, now());
    }
    if (gives) {
      std::lock_guard counted(codes_m);
      ++redeeming;
    }
  }
  if (!gives) {
    n_bad_codes.fetch_add(1);
    if (live) return redeemed::bad_code_live;
    (void)ch.cancel(kCancelWaitMs, "bad-code");
    return redeemed::refused;
  }
  struct done_redeeming {
    state& s;
    ~done_redeeming() {
      std::lock_guard lock(s.codes_m);
      --s.redeeming;
    }
  } counted{*this};
  std::optional<grants::grant> g;
  // A desktop (pair_msg::kind "desktop": it opens the folders, it backs nothing up)
  // starts as "can view files" whatever the code gave; an admin may change it
  // (serve_admin grant {role}). A plain code's desktop is no guest.
  const bool plain_code = !gives->any();
  if (p && p->kind == kDeviceDesktop) gives->backup = false;
  if (gives->any()) {
    grants::grant x;
    const auto t = now();
    x.expires = gives->for_s != 0 ? t + gives->for_s : 0;
    x.roots = gives->roots;
    x.albums = gives->albums;
    x.guest = !plain_code;
    x.created = t;
    x.backup = gives->backup;
    g = std::move(x);
  }
  bool full = false;
  if (!set_access(p->name.empty() ? std::string("Phone") : p->name, peer, g, full)) {
    (void)ch.cancel(kCancelWaitMs, full ? "too-many" : "error");
    return redeemed::refused;
  }
  // A computer is its own user of the LAN share (§12): its account waits for the elevated step.
  if (p->kind == kDeviceDesktop) note_desk(peer, true);
  n_paired.fetch_add(1);
  return ch.send(msg::serve_paired, std::string_view("{}")).has_value() ? redeemed::paired : redeemed::refused;
}

std::pair<end_code, std::string> server::state::admin(conn& c, std::string_view request) {
  const auto doc = json::parse(request, 4);
  const std::string* what = doc ? doc->str("do") : nullptr;
  if (!what) return {end_code::bad_request, {}};
  const auto text = [&](const char* k) -> std::string {
    const std::string* v = doc->str(k);
    return v ? *v : std::string();
  };
  const auto device_key = [&]() -> std::optional<std::array<std::uint8_t, 32>> { return parse_key_hex(text("key")); };

  // ---- another device's admin (remote-admin.md) ----
  // Never without the passphrase: a paired device alone is not the owner. Even with none
  // set (where the owner's own session needs no unlock), it is refused.
  const bool unlock_step = *what == "owner_status" || *what == "challenge" || *what == "unlock" || *what == "lock";
  if (!c.is_owner && !unlock_step) {
    owner::verifier v;
    const auto s = owner::load(*store, v);
    if (s == owner::stored::unreadable) return {end_code::error, {}};
    if (s == owner::stored::none) return refusal_json("no-passphrase");
    if (auto refused = needs_unlock(c)) return *refused;
  }

  // ---- the passphrase (docs/plans/nas-owner-and-guests.md §3) ----
  if (*what == "owner_status") {
    owner::verifier v;
    const auto s = owner::load(*store, v);
    const bool unlocked = s == owner::stored::set && !needs_unlock(c);
    json::writer w;
    w.begin_object().key("passphrase").string(stored_name(s));
    w.key("unlocked_s").integer(
        unlocked ? std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::seconds>(c.unlocked_until - steady()).count()) : 0);
    w.key("locked_until").integer(locked_until(owner_counter));
    w.key("relay").string(cfg()->relay);  // the address only, as in the caps
    w.key("phone_lock").boolean(cfg()->phone_lock);
    w.key("phone_lock_pin").boolean(cfg()->phone_lock && cfg()->phone_lock_pin.has_value());
    if (vpn_offered) {
      std::lock_guard vl(vpn_m);
      w.key("vpn_port").integer(cfg()->vpn_port).key("vpn_running").boolean(vpn_relay != nullptr);
      if (vpn_relay) w.key("vpn_listening").integer(vpn_relay->port());
    }
    w.end_object();
    return {end_code::ok, w.take()};
  }
  if (*what == "challenge") {
    owner::verifier v;
    const auto s = owner::load(*store, v);
    if (s == owner::stored::unreadable) return {end_code::error, {}};
    if (s == owner::stored::none) return refusal_json("no-passphrase");
    if (const auto until = locked_until(owner_counter)) return refusal_json("locked-out", until);
    randombytes_buf(c.nonce.data(), c.nonce.size());
    c.has_nonce = true;
    c.nonce_at = steady();
    json::writer w;
    w.begin_object();
    challenge_fields(w, v, c.nonce);
    w.end_object();
    return {end_code::ok, w.take()};
  }
  if (*what == "unlock") {
    const auto sig = from_hex<64>(doc->str("sig"));
    if (!sig) return {end_code::bad_request, {}};
    // One answer per challenge, and only a fresh one.
    const bool fresh = c.has_nonce && steady() - c.nonce_at <= std::chrono::seconds(owner::kChallengeSeconds);
    c.has_nonce = false;
    if (!fresh) return refusal_json("no-challenge");
    owner::verifier v;
    const auto s = owner::load(*store, v);
    if (s == owner::stored::unreadable) return {end_code::error, {}};
    if (s == owner::stored::none) return refusal_json("no-passphrase");
    std::string why;
    std::int64_t until = 0;
    if (!answer(owner_counter, v, *sig, *c.ch, c.nonce, why, until)) return refusal_json(why, until);
    n_unlocks.fetch_add(1);
    c.unlocked_until = steady() + std::chrono::seconds(owner::kUnlockSeconds);
    c.unlocked_pk = v.pk;
    c.unlocked_set = v.set;
    if (!c.is_owner) note_remote_unlock(c);
    json::writer w;
    w.begin_object().key("unlocked_s").integer(owner::kUnlockSeconds).end_object();
    return {end_code::ok, w.take()};
  }
  if (*what == "lock") {
    c.unlocked_until = {};
    c.remote_admin_until_ms.store(0);
    c.has_nonce = false;
    return {end_code::ok, "{}"};
  }
  if (*what == "set_passphrase") {
    // None yet: the owner's device key is enough (call C4). Set: unlocked.
    if (auto refused = needs_unlock(c)) return *refused;
    auto next = parse_new_verifier(doc->find("set"), now());
    if (!next) return {end_code::bad_request, {}};
    std::lock_guard lock(pass_m);
    if (!owner::save(*store, *next)) return {end_code::error, {}};
    owner::verifier back;
    if (owner::load(*store, back) != owner::stored::set || back.pk != next->pk) return {end_code::error, {}};
    c.unlocked_until = {};  // this session unlocks again, with the new one
    return {end_code::ok, "{}"};
  }
  // What adds access, or changes what is served, needs an unlocked session
  // once there is a passphrase (§3.4). Revoking and reading never do.
  if (*what == "add_device" || *what == "pair_code" || *what == "add_root" || *what == "remove_root" ||
      *what == "set_relay" || *what == "set_backup" || *what == "set_vpn" ||
      // A folder's trash (#834): putting a file back changes what is served, emptying deletes for good.
      *what == "trash_restore" || *what == "trash_empty" || *what == "set_trash_days") {
    // (grant and guest_code check for themselves.)
    if (auto refused = needs_unlock(c)) return *refused;
  }

  // ---- the self-hosted computer's users (docs/plans/self-host-users-smb.md §4) ----
  // Names and roles only: no password is ever sent or kept. Reading needs no
  // unlock; adding or changing one adds access and needs it; removing does not.
  if (*what == "users" || *what == "user_set" || *what == "user_remove") {
    if (*what == "user_set") {
      if (auto refused = needs_unlock(c)) return *refused;
    }
    std::lock_guard lock(devices_m);
    std::unique_ptr<net::instance_lock> held;
    if (*what != "users" && !may_change_devices(held)) return {end_code::error, {}};
    std::vector<share_users::user> list;
    if (!share_users::load(*store, list)) return {end_code::error, {}};
    if (*what == "user_set") {
      share_users::user u;
      u.name = text("name");
      const auto r = share_users::parse_role(text("role"));
      if (!r) return {end_code::bad_request, {}};
      u.r = *r;
      if (const json::value* f = doc->find("folders")) {
        if (f->k != json::kind::array) return {end_code::bad_request, {}};
        std::vector<std::string> labels;
        for (const auto& e : f->a) {
          if (e.k != json::kind::string) return {end_code::bad_request, {}};
          labels.push_back(e.s);
        }
        u.folders = std::move(labels);
      }
      const std::string why = share_users::upsert(list, std::move(u), now());
      if (why == "too-many") return {end_code::too_many, {}};
      if (!why.empty()) return {end_code::bad_request, {}};
      if (!share_users::save(*store, list)) return {end_code::error, {}};
    } else if (*what == "user_remove") {
      if (!share_users::remove(list, text("name"))) return {end_code::not_found, {}};
      if (!share_users::save(*store, list)) return {end_code::error, {}};
    }
    json::writer w;
    w.begin_object().key("users").begin_array();
    for (const auto& u : list) {
      w.begin_object().key("name").string(u.name).key("role").string(share_users::role_name(u.r));
      if (u.folders) {
        w.key("folders").begin_array();
        for (const auto& f : *u.folders) w.string(f);
        w.end_array();
      }
      w.key("applied").integer(u.applied).end_object();
    }
    w.end_array().end_object();
    return {end_code::ok, w.take()};
  }

  if (*what == "devices") {
    bool waiting = false;
    {
      std::lock_guard lock(codes_m);
      const auto now = clock::now();
      std::erase_if(codes, [&](const waiting_code& w) { return w.deadline <= now; });
      waiting = !codes.empty() || redeeming > 0;
    }
    std::vector<people::person> folk;
    (void)people::load(*store, folk);  // unreadable: no one is named, the devices still listed
    json::writer w;
    w.begin_object().key("code_waiting").boolean(waiting);
    if (const auto leaving = shares_leaving(); leaving > 0) w.key("shares_leaving").integer(leaving);
    w.key("devices").begin_array();
    for (const auto& d : known::load(*store)) {
      w.begin_object().key("name").string(d.name).key("key").string(key_hex(d.key));
      if (const auto* p = people::owner_of(folk, d.key)) w.key("person").string(p->name);
      if (remote_admin_now(d.key)) w.key("admin_now").boolean(true);  // signed in as admin from it, now
      device_access acc;
      acc.a = access::full;
      if (const std::string share = desk_word(d.key, acc); !share.empty()) {
        w.key("desktop").boolean(true).key("share").string(share);
      }
      w.end_object();
    }
    w.end_array().end_object();
    return {end_code::ok, w.take()};
  }
  // ---- people a device belongs to (self-host-users-smb.md §13) ----
  // A person's role is every device of theirs' role: set through `grant {role}` for each, so
  // "change" needs the unlock exactly as a device's own would.
  const auto apply_role = [&](const std::array<std::uint8_t, 32>& key, const std::string& role) {
    json::writer g;
    g.begin_object().key("do").string("grant").key("key").string(key_hex(key)).key("role").string(role).end_object();
    return admin(c, g.take());
  };
  const auto people_json = [](const std::vector<people::person>& folk) {
    json::writer w;
    w.begin_object().key("people").begin_array();
    for (const auto& p : folk) {
      w.begin_object().key("name").string(p.name).key("role").string(p.role).key("devices").begin_array();
      for (const auto& d : p.devices) w.string(key_hex(d));
      w.end_array().end_object();
    }
    w.end_array().end_object();
    return w.take();
  };
  if (*what == "people") {
    std::vector<people::person> folk;
    if (!people::load(*store, folk)) return {end_code::error, {}};
    return {end_code::ok, people_json(folk)};
  }
  if (*what == "person_set" || *what == "person_remove" || *what == "device_person") {
    const std::string role = text("role");
    if (*what == "person_set" && role == "change") {
      if (auto refused = needs_unlock(c)) return *refused;
    }
    std::vector<people::person> folk;
    std::vector<std::array<std::uint8_t, 32>> follow;  // devices whose role is now their person's
    std::string their_role;
    // The device's access, read before the lists' lock (access_of takes it).
    const auto key = *what == "device_person" ? device_key() : std::nullopt;
    const auto acc = key ? access_of(*key) : device_access{};
    {
      std::lock_guard lock(devices_m);
      std::unique_ptr<net::instance_lock> held;
      if (!may_change_devices(held)) return {end_code::error, {}};
      if (!people::load(*store, folk)) return {end_code::error, {}};
      if (*what == "person_set") {
        const std::string why = people::set(folk, text("name"), role);
        if (why == "too-many") return {end_code::too_many, {}};
        if (!why.empty()) return {end_code::bad_request, {}};
        if (const auto* p = people::find(folk, *people::clean_name(text("name")))) {
          follow = p->devices;
          their_role = p->role;
        }
      } else if (*what == "person_remove") {
        if (!people::remove(folk, text("name"))) return {end_code::not_found, {}};
      } else {
        if (!key) return {end_code::bad_request, {}};
        if (acc.a == access::none) return {end_code::not_found, {}};
        const std::string to = text("person");
        const std::string why = people::link(folk, *key, to);
        if (why == "not-found") return {end_code::not_found, {}};
        if (!why.empty()) return {end_code::too_many, {}};
        if (!to.empty()) {
          their_role = people::find(folk, to)->role;
          // Taking a person's "change" adds access: the unlock, before anything is kept.
          if (their_role == "change" && want_of(acc).role != "change") {
            if (auto refused = needs_unlock(c)) return *refused;
          }
          follow.push_back(*key);
        }
      }
      if (!people::save(*store, folk)) return {end_code::error, {}};
    }
    for (const auto& k : follow) {
      if (access_of(k).a == access::none) continue;  // unpaired meanwhile
      if (auto done = apply_role(k, their_role); done.first != end_code::ok) return done;
    }
    return {end_code::ok, people_json(folk)};
  }
  if (*what == "rename") {
    // {"key","name"}: a device's nickname on this server's lists. It adds no access: no unlock.
    const auto key = device_key();
    std::string name = text("name");
    while (!name.empty() && (name.back() == ' ' || name.front() == ' ')) {
      if (name.back() == ' ') name.pop_back();
      else name.erase(name.begin());
    }
    if (!key || name.empty() || name.size() > known::kMaxName ||
        std::any_of(name.begin(), name.end(), [](char ch) { return static_cast<unsigned char>(ch) < 0x20; })) {
      return {end_code::bad_request, {}};
    }
    const auto acc = access_of(*key);
    if (acc.a == access::none) return {end_code::not_found, {}};
    if (acc.a == access::unreadable) return {end_code::error, {}};
    bool full = false;
    if (!set_access(name, *key, acc.a == access::full ? std::nullopt : acc.g, full)) {
      return {full ? end_code::too_many : end_code::error, {}};
    }
    return {end_code::ok, "{}"};
  }
  if (*what == "set_computer") {
    // {"key"}: a device paired before this service kept its computers (0.1.48, 2026-11-28) is
    // listed as a phone, so it gets neither a share login at home (§12) nor the admin offer
    // (remote-admin.md "Why a computer is refused"). The owner says it is a computer; it
    // keeps the access it has (its role stays). It adds access: unlocked only.
    // Its next hello has the new caps (the computer reconnects to ask).
    const auto key = device_key();
    if (!key) return {end_code::bad_request, {}};
    if (auto refused = needs_unlock(c)) return *refused;
    const auto acc = access_of(*key);
    if (acc.a == access::none) return {end_code::not_found, {}};
    if (acc.a == access::unreadable) return {end_code::error, {}};
    if (acc.g && acc.g->guest) return {end_code::refused, {}};  // a guest is never a computer user
    std::vector<device_shares::desk> desks;
    if (!device_shares::load(*store, desks)) return {end_code::error, {}};
    if (const auto* d = device_shares::find(desks, *key); d && !d->gone) return {end_code::ok, "{}"};
    note_desk(*key, true);
    if (!device_shares::load(*store, desks)) return {end_code::error, {}};
    const auto* d = device_shares::find(desks, *key);
    return d && !d->gone ? std::pair<end_code, std::string>{end_code::ok, "{}"} : std::pair<end_code, std::string>{end_code::too_many, {}};
  }
  if (*what == "add_device") {
    const auto key = device_key();
    if (!key) return {end_code::bad_request, {}};
    bool full = false;
    if (!add_device(text("name"), *key, full)) return {full ? end_code::too_many : end_code::error, {}};
    return {end_code::ok, "{}"};
  }
  if (*what == "revoke") {
    const auto key = device_key();
    if (!key) return {end_code::bad_request, {}};
    {
      std::lock_guard lock(devices_m);
      std::unique_ptr<net::instance_lock> held;
      if (!may_change_devices(held)) return {end_code::error, {}};
      auto devices = known::load(*store);
      std::vector<grants::grant> limited;
      if (!grants::load(*store, limited)) return {end_code::error, {}};
      const auto before = devices.size() + limited.size();
      std::erase_if(devices, [&](const known::device& d) { return d.key == *key; });
      std::erase_if(limited, [&](const grants::grant& g) { return g.key == *key; });
      if (devices.size() + limited.size() == before) return {end_code::not_found, {}};
      if (!grants::save(*store, limited)) return {end_code::error, {}};
      if (!known::save(*store, devices) || known::load(*store).size() != devices.size()) return {end_code::error, {}};
      // A computer's share account goes too, at the next elevated step (§12).
      std::vector<device_shares::desk> desks;
      if (device_shares::load(*store, desks) && device_shares::remove(desks, *key)) {
        (void)device_shares::save(*store, desks);
      }
      // And it belongs to nobody any more (§13).
      std::vector<people::person> folk;
      if (people::load(*store, folk) && people::forget_device(folk, *key)) (void)people::save(*store, folk);
    }
    cut_unpaired();
    return {end_code::ok, "{}"};
  }
  // ---- timed and scoped access (docs/plans/nas-owner-and-guests.md §5) ----
  if (*what == "grants") {
    // The limited devices, and expired ones still listed. `devices` never
    // lists them: a desktop from before this would serve them unlimited.
    std::vector<grants::grant> limited;
    if (!grants::load(*store, limited)) return {end_code::error, {}};
    std::vector<people::person> folk;
    (void)people::load(*store, folk);
    const auto t = now();
    json::writer w;
    w.begin_object().key("now").integer(t).key("grants").begin_array();
    for (const auto& g : limited) {
      if (t >= g.expires + grants::kExpiredKeptSeconds && g.expires != 0) continue;
      w.begin_object().key("name").string(g.name).key("key").string(key_hex(g.key));
      w.key("expires").integer(g.expires).key("expired").boolean(g.expired(t)).key("guest").boolean(g.guest);
      w.key("backup").boolean(g.backup);
      if (g.roots) {
        w.key("roots").begin_array();
        for (const auto& r : *g.roots) w.string(r);
        w.end_array();
      }
      if (const auto* p = people::owner_of(folk, g.key)) w.key("person").string(p->name);
      if (remote_admin_now(g.key)) w.key("admin_now").boolean(true);  // signed in as admin from it, now
      device_access acc;
      acc.a = access::live;
      acc.g = g;
      if (const std::string share = desk_word(g.key, acc); !share.empty()) {
        w.key("desktop").boolean(true).key("share").string(share);
      }
      w.end_object();
    }
    w.end_array().end_object();
    return {end_code::ok, w.take()};
  }
  if (*what == "grant") {
    // {"key", "for_s" | "forever":true, "roots":[...] | "all_roots":true}:
    // a device's limit from now. Extending, widening or lifting it adds access
    // and needs an unlock; shortening or narrowing does not (§3.4).
    const auto key = device_key();
    if (!key) return {end_code::bad_request, {}};
    const auto acc = access_of(*key);
    if (acc.a == access::none) return {end_code::not_found, {}};
    if (acc.a == access::unreadable) return {end_code::error, {}};
    const auto t = now();
    const auto for_s = doc->integer("for_s");
    const bool forever = doc->boolean("forever") == true;
    // "backup" (phone backup, B2) alone keeps the expiry and the folders as they are.
    // "role" says the same in the words the host's users have: "change" may write, "view" not.
    std::optional<bool> backup_flag = doc->find("backup") ? doc->boolean("backup") : std::nullopt;
    if (doc->find("backup") && !backup_flag) return {end_code::bad_request, {}};
    if (const std::string* role = doc->str("role")) {
      if ((*role != "change" && *role != "view") || doc->find("backup")) return {end_code::bad_request, {}};
      backup_flag = *role == "change";
    } else if (doc->find("role")) {
      return {end_code::bad_request, {}};
    }
    const bool keep_time = !forever && !for_s && backup_flag.has_value();
    if ((!keep_time && forever == for_s.has_value()) || (for_s && (*for_s <= 0 || *for_s > grants::kMaxSeconds))) {
      return {end_code::bad_request, {}};
    }
    std::optional<std::vector<std::string>> roots;
    const bool all_roots = doc->boolean("all_roots") == true;
    if (const json::value* r = doc->find("roots")) {
      if (all_roots || r->k != json::kind::array || r->a.size() > grants::kMaxRootIds) return {end_code::bad_request, {}};
      std::vector<std::string> ids;
      for (const auto& e : r->a) {
        if (e.k != json::kind::string || !lower_hex(e.s, 16)) return {end_code::bad_request, {}};
        ids.push_back(e.s);
      }
      roots = std::move(ids);
    } else if (!all_roots) {
      roots = acc.g ? acc.g->roots : std::nullopt;  // unchanged
    }
    const std::int64_t old_expires = acc.a == access::full ? 0 : acc.g->expires;
    const auto old_roots = acc.a == access::full ? std::nullopt : acc.g->roots;
    const bool old_backup = acc.a == access::full || acc.g->backup;
    // "Until I remove it" for every folder is no limit at all: backup comes with it (B2), unless
    // the request says otherwise. (It needs the unlock already: it is longer.)
    const bool new_backup = backup_flag.value_or(forever && !roots ? true : old_backup);
    const std::int64_t new_expires = keep_time ? old_expires : forever ? 0 : t + *for_s;
    // Later than it was (or none, where it had one), or a folder it could not see.
    const bool longer = (new_expires == 0 && old_expires != 0) || (old_expires != 0 && new_expires > std::max(old_expires, t));
    const bool wider = old_roots.has_value() && (!roots || std::any_of(roots->begin(), roots->end(), [&](const std::string& id) {
      return std::find(old_roots->begin(), old_roots->end(), id) == old_roots->end();
    }));
    // Turning backup on adds access too (B2); off takes it away and needs nothing.
    if (longer || wider || (new_backup && !old_backup)) {
      if (auto refused = needs_unlock(c)) return *refused;
    }
    std::optional<grants::grant> g;
    if (new_expires != 0 || roots || !new_backup) {
      grants::grant x;
      x.expires = new_expires;
      x.roots = roots;
      x.guest = acc.g && acc.g->guest;
      x.created = acc.g ? acc.g->created : t;
      x.backup = new_backup;
      g = std::move(x);
    }
    const std::string name = acc.a == access::full ? [&] {
      for (const auto& d : known::load(*store)) {
        if (d.key == *key) return d.name;
      }
      return std::string("Phone");
    }() : acc.g->name;
    bool full = false;
    if (!set_access(name, *key, g, full)) return {full ? end_code::too_many : end_code::error, {}};
    cut_unpaired();  // a shortened or narrowed one takes effect now
    json::writer w;
    w.begin_object().key("expires").integer(new_expires).key("backup").boolean(new_backup).end_object();
    return {end_code::ok, w.take()};
  }
  if (*what == "guest_code") {
    // {"code","ttl_ms","for_s","roots"?}: a pairing code whose phone gets a
    // limit, from when it is redeemed (call C7). Its own verb, so a service
    // from before this answers `unsupported` rather than pairing it unlimited.
    if (auto refused = needs_unlock(c)) return *refused;
    const std::string code = text("code");
    const auto ttl = doc->integer("ttl_ms");
    const auto for_s = doc->integer("for_s");
    if (!lower_hex(code, kPairCodeChars) || !ttl || *ttl <= 0 || *ttl > kMaxPairTtlMs || !for_s || *for_s <= 0 ||
        *for_s > grants::kMaxSeconds) {
      return {end_code::bad_request, {}};
    }
    grants::limit gives;
    gives.for_s = *for_s;
    gives.backup = doc->boolean("backup").value_or(false);  // a guest backs nothing up unless the owner says (B2)
    if (const json::value* r = doc->find("roots")) {
      if (r->k != json::kind::array || r->a.size() > grants::kMaxRootIds) return {end_code::bad_request, {}};
      std::vector<std::string> ids;
      for (const auto& e : r->a) {
        if (e.k != json::kind::string || !lower_hex(e.s, 16)) return {end_code::bad_request, {}};
        ids.push_back(e.s);
      }
      gives.roots = std::move(ids);
    }
    // Albums (docs/plans/albums.md §5): a guest who sees only these albums' items. Always given
    // with `roots` (none when the card chose none), so an older service gives no folders.
    if (const json::value* r = doc->find("albums")) {
      if (r->k != json::kind::array || r->a.empty() || r->a.size() > grants::kMaxAlbumIds) return {end_code::bad_request, {}};
      std::vector<std::string> ids;
      for (const auto& e : r->a) {
        if (e.k != json::kind::string || e.s.size() < 16 || !lower_hex(e.s, e.s.size()) || e.s.size() > 32) {
          return {end_code::bad_request, {}};
        }
        ids.push_back(e.s);
      }
      gives.albums = std::move(ids);
      if (!gives.roots) gives.roots = std::vector<std::string>{};
    }
    std::lock_guard lock(codes_m);
    codes.clear();  // one code at a time, as pair_code
    codes.push_back({code_hash(code), clock::now() + std::chrono::milliseconds(*ttl), std::move(gives)});
    return {end_code::ok, "{}"};
  }
  if (*what == "pair_code") {
    const std::string code = text("code");
    const auto ttl = doc->integer("ttl_ms");
    if (!lower_hex(code, kPairCodeChars) || !ttl || *ttl <= 0 || *ttl > kMaxPairTtlMs) return {end_code::bad_request, {}};
    // One code at a time: a new one withdraws the last, so a photo of an
    // older QR is worth nothing once the card has moved on.
    std::lock_guard lock(codes_m);
    codes.clear();
    codes.push_back({code_hash(code), clock::now() + std::chrono::milliseconds(*ttl), {}});
    return {end_code::ok, "{}"};
  }
  if (*what == "pair_cancel") {
    std::lock_guard lock(codes_m);
    codes.clear();
    return {end_code::ok, "{}"};
  }
  if (*what == "roots") {
    // To the owner alone: the NAS's own paths, which no phone is ever told.
    json::writer w;
    w.begin_object().key("roots").begin_array();
    for (const auto& r : cfg()->roots) {
      w.begin_object().key("id").string(r.id).key("label").string(r.label).key("path").string(r.path);
      if (r.backup) {
        stat_info space;
        book.space(r, space);
        w.key("backup").begin_object();
        w.key("limit").integer(static_cast<std::int64_t>(r.limit)).key("reserve").integer(static_cast<std::int64_t>(r.reserve));
        w.key("used").integer(static_cast<std::int64_t>(space.used)).key("room").integer(static_cast<std::int64_t>(space.room));
        w.end_object();
      }
      // What its trash holds (#834): still on that disk, and in a backup folder's count, until emptied.
      if (const auto t = trash::size_of(r); t.files != 0 || t.bytes != 0) {
        w.key("trash").begin_object().key("bytes").integer(static_cast<std::int64_t>(t.bytes));
        w.key("files").integer(static_cast<std::int64_t>(t.files)).end_object();
      }
      w.end_object();
    }
    w.end_array();
    w.key("trash_days").integer(cfg()->trash_days);  // the trash's automatic emptying (#834)
    w.end_object();
    return {end_code::ok, w.take()};
  }
  if (*what == "set_trash_days") {
    // {"days": 0 | 30 | 90 | 365}: every folder's trash empties itself of days that old (0: never).
    const auto days = doc->integer("days");
    if (!days || !trash::valid_auto_days(*days)) return {end_code::bad_request, {}};
    {
      std::lock_guard lock(claim_m);  // one change of serve.json at a time
      config next = *cfg();
      next.trash_days = *days;
      if (!publish_config(std::move(next))) return {end_code::error, {}};
    }
    {
      std::lock_guard lock(trash_m);
      trash_poke = true;  // applied now, not at the next day
    }
    trash_cv.notify_all();
    return {end_code::ok, "{}"};
  }
  // ---- a named folder's trash (#834, serve_trash.h): its owner sees, restores and empties it ----
  if (*what == "trash_list" || *what == "trash_restore" || *what == "trash_empty") {
    const auto all = cfg();
    const std::string id = text("root");
    const auto it = std::find_if(all->roots.begin(), all->roots.end(), [&](const root_config& r) { return r.id == id; });
    if (it == all->roots.end()) return {end_code::not_found, {}};
    // A drive that is gone reads as offline, never as an empty trash (nor a place to restore to).
    const auto st = io::stat_beneath(it->path, "");
    if ((root_present && !root_present(*it)) || !st || !st->is_directory) {
      return {end_code::not_found, "{\"why\":\"offline\"}"};
    }
    if (*what == "trash_list") {
      const auto offset = doc->integer("offset").value_or(0);
      const auto limit = doc->integer("limit").value_or(0);
      if (offset < 0 || limit < 0) return {end_code::bad_request, {}};
      return trash::list(*it, static_cast<std::size_t>(offset), static_cast<std::size_t>(limit));
    }
    if (*what == "trash_restore") return trash::restore(*it, text("day"), text("rel"), &book);
    std::optional<std::int64_t> older;
    if (doc->find("older_than_days")) {
      older = doc->integer("older_than_days");
      if (!older || *older < 0) return {end_code::bad_request, {}};
    }
    return trash::empty(*it, older, now(), &book);
  }
  // A backup folder's storage limit and reserve, both bytes ({"limit","reserve"}).
  const auto backup_sizes = [&](const json::value& b, std::uint64_t& limit, std::uint64_t& reserve) {
    const auto l = b.integer("limit");
    const auto r = b.find("reserve") ? b.integer("reserve") : std::optional<std::int64_t>(static_cast<std::int64_t>(kDefaultReserve));
    if (!l || *l <= 0 || !r || *r < 0) return false;
    limit = static_cast<std::uint64_t>(*l);
    reserve = static_cast<std::uint64_t>(*r);
    return true;
  };
  if (*what == "set_backup") {
    // Changing either one moves and removes nothing: a lower limit only stops new writes.
    // {"id","backup":false}: no longer a backup folder (its files stay; phones stop writing).
    const std::string id = text("id");
    const json::value* b = doc->find("backup");
    if (b && b->k == json::kind::boolean && !b->b) {
      std::lock_guard lock(claim_m);
      config next = *cfg();
      auto it = std::find_if(next.roots.begin(), next.roots.end(), [&](const root_config& r) { return r.id == id; });
      if (it == next.roots.end()) return {end_code::not_found, {}};
      it->backup = false;
      it->limit = it->reserve = 0;
      if (!publish_config(std::move(next))) return {end_code::error, {}};
      return {end_code::ok, "{}"};
    }
    std::uint64_t limit = 0, reserve = 0;
    if (!b || b->k != json::kind::object || !backup_sizes(*b, limit, reserve)) return {end_code::bad_request, {}};
    std::lock_guard lock(claim_m);
    config next = *cfg();
    auto it = std::find_if(next.roots.begin(), next.roots.end(), [&](const root_config& r) { return r.id == id; });
    if (it == next.roots.end()) return {end_code::not_found, {}};
    if (it->label == kCatalogueLabel) return {end_code::refused, {}};  // the catalogue is never a backup folder
    it->backup = true;
    it->limit = limit;
    it->reserve = reserve;
    if (!publish_config(std::move(next))) return {end_code::error, {}};
    return {end_code::ok, "{}"};
  }
  if (*what == "add_root") {
    std::string label = text("label");
    const std::string path = text("path");
    const bool absolute = !path.empty() && (path.front() == '/' || (path.size() > 2 && path[1] == ':' && (path[2] == '\\' || path[2] == '/')));
    if (!absolute || label.empty() || label.size() > kMaxLabelBytes) return {end_code::bad_request, {}};
    std::error_code ec;
    if (!std::filesystem::is_directory(std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size())), ec)) {
      return {end_code::not_found, {}};
    }
    std::lock_guard lock(claim_m);  // one change of the folders at a time
    config next = *cfg();
    if (next.roots.size() >= kMaxRoots) return {end_code::too_many, {}};
    const std::string id = new_root_id();
    root_config added{id, std::move(label), path};
    if (const json::value* b = doc->find("backup")) {
      if (b->k != json::kind::object || !backup_sizes(*b, added.limit, added.reserve)) return {end_code::bad_request, {}};
      added.backup = true;
    }
    next.roots.push_back(std::move(added));
    if (!publish_config(std::move(next))) return {end_code::error, {}};
    json::writer w;
    w.begin_object().key("id").string(id).end_object();
    return {end_code::ok, w.take()};
  }
  if (*what == "set_vpn") {
    // The NAS as a VPN host: this service's own relay forwards the owner's
    // laptop traffic out (TCP 80, 443, UDP 53; never a private, loopback or
    // link-local address: no VPN into the home network), as `driftwire host vpn
    // on` makes a computer's. On answers the port and the key, once, for the
    // owner's relay line; the key stays in the store.
    if (!vpn_offered) return {end_code::refused, {}};
    const bool on = doc->boolean("on").value_or(false);
    const auto asked = doc->integer("port").value_or(0);
    if (asked < 0 || asked > 65535) return {end_code::bad_request, {}};
    std::string key;
    std::uint16_t vpn_port_now = 0;
    {
      std::lock_guard lock(claim_m);
      config next = *cfg();
      if (on) {
        if (store->exists(kVpnKeyName)) {
          auto v = store->get(kVpnKeyName);
          if (!v || v->size() < relay::kMinKeyChars) return {end_code::error, {}};
          key.assign(v->begin(), v->end());
          sodium_memzero(v->data(), v->size());
        } else {
          key = relay::random_key();
          if (!store->put(kVpnKeyName, std::span(reinterpret_cast<const std::uint8_t*>(key.data()), key.size()))) {
            return {end_code::error, {}};
          }
        }
        vpn_port_now = asked != 0 ? static_cast<std::uint16_t>(asked) : next.vpn_port != 0 ? next.vpn_port : relay::kDefaultPort;
      }
      next.vpn_port = vpn_port_now;
      if (!publish_config(std::move(next))) {
        sodium_memzero(key.data(), key.size());
        return {end_code::error, {}};
      }
    }
    std::lock_guard vl(vpn_m);
    const bool running = apply_vpn_locked(vpn_port_now);
    json::writer w;
    w.begin_object().key("vpn_port").integer(vpn_port_now).key("vpn_running").boolean(running);
    if (vpn_relay) w.key("vpn_listening").integer(vpn_relay->port());
    // The web-site look's port when it listens: the code is then its (relay-tls).
    if (vpn_relay && vpn_relay->tls_port() != 0) w.key("tls_port").integer(vpn_relay->tls_port());
    if (on) w.key("key").string(key);
    w.end_object();
    sodium_memzero(key.data(), key.size());
    return {end_code::ok, w.take()};
  }
  if (*what == "set_relay") {
    // The person's own relay: the address in serve.json, the key in the
    // secret store. Empty address: no relay (the waiters stop).
    const std::string address = text("address");
    const std::string key = text("key");
    std::string host;
    std::uint16_t relay_port = 0;
    if (!address.empty() && (!parse_relay_address(address, host, relay_port) || key.size() < relay::kMinKeyChars ||
                             key.size() > 4096)) {
      return {end_code::bad_request, {}};
    }
    {
      std::lock_guard lock(claim_m);
      if (!address.empty()) {
        const std::vector<std::uint8_t> bytes(key.begin(), key.end());
        if (!store->put(kRelayKeyName, bytes)) return {end_code::error, {}};
      } else {
        (void)store->erase(kRelayKeyName);
      }
      config next = *cfg();
      next.relay = address;
      if (!publish_config(std::move(next))) return {end_code::error, {}};
    }
    {
      std::lock_guard lock(relay_m);
      relay_poke = true;
    }
    relay_cv.notify_all();
    return {end_code::ok, "{}"};
  }
  if (*what == "set_phone_lock") {
    // Phones must lock the app (kCapsLock): {"on": bool, "pin"?: lock_pin verifier}. The desktop
    // makes the verifier; the PIN itself never comes here. On asks more of phones and adds no
    // access. Off takes a protection away, and a PIN on a lock already on adds a way in for a
    // phone without Face ID: both need the unlock once there is a passphrase. On with no "pin"
    // keeps the PIN there is (a desktop older than PINs); off removes it.
    const auto on = doc->boolean("on");
    if (!on) return {end_code::bad_request, {}};
    std::optional<lock_pin::verifier> pin;
    if (const json::value* p = doc->find("pin")) {
      pin = lock_pin::parse_value(*p);
      if (!pin || !*on) return {end_code::bad_request, {}};
    }
    const auto before = cfg();
    if (!*on || (pin && before->phone_lock && before->phone_lock_pin != pin)) {
      if (auto refused = needs_unlock(c)) return *refused;
    }
    {
      std::lock_guard lock(claim_m);  // one change of serve.json at a time
      config next = *cfg();
      next.phone_lock = *on;
      if (!*on) {
        next.phone_lock_pin.reset();
      } else if (pin) {
        next.phone_lock_pin = *pin;
      }
      if (!publish_config(std::move(next))) return {end_code::error, {}};
    }
    // Phones learn it at their next session's caps (each return to the app starts one).
    return {end_code::ok, "{}"};
  }
  if (*what == "set_addresses") {
    // Where paired devices find the service (kCapsAddresses), as the owner's desktop knows them:
    // {"local"?,"public"?}, each "host:port" or "" for none; a member left out stays as it is.
    // No unlock: it adds no access, and a device only ever reaches this service's key by it.
    std::lock_guard lock(claim_m);  // one change of serve.json at a time
    config next = *cfg();
    for (auto [k, into] : {std::pair{"local", &next.local}, std::pair{"public", &next.public_name}}) {
      if (!doc->find(k)) continue;
      const std::string* v = doc->str(k);
      std::string host;
      std::uint16_t p = 0;
      if (!v || v->size() > kMaxAddressBytes || (!v->empty() && !parse_relay_address(*v, host, p))) {
        return {end_code::bad_request, {}};
      }
      *into = *v;
    }
    if (!publish_config(std::move(next))) return {end_code::error, {}};
    return {end_code::ok, "{}"};
  }
  if (*what == "remove_root") {
    const std::string id = text("id");
    {
      std::lock_guard lock(claim_m);
      config next = *cfg();
      const auto before = next.roots.size();
      std::erase_if(next.roots, [&](const root_config& r) { return r.id == id; });
      if (next.roots.size() == before) return {end_code::not_found, {}};
      if (next.roots.empty()) return {end_code::refused, {}};  // a service must serve something
      if (!publish_config(std::move(next))) return {end_code::error, {}};
    }
    cut_sessions(&c);  // a read of that folder stops now, and the phone comes back without it
    return {end_code::ok, "{}"};
  }
  return {end_code::unsupported, {}};
}

void server::state::cut_sessions(const conn* except) {
  std::vector<std::shared_ptr<conn>> live;
  {
    std::lock_guard all(conns_m);
    for (auto& c : conns) {
      if (c.get() == except) continue;
      std::lock_guard lock(c->m);
      if (c->has_device && c->ch) {
        c->has_device = false;
        live.push_back(c);
      }
    }
  }
  for (auto& c : live) (void)c->ch->cancel(kCancelWaitMs, "folders-changed");
}

std::vector<std::array<std::uint8_t, 32>> server::connected_devices() const {
  std::vector<std::array<std::uint8_t, 32>> out;
  {
    std::lock_guard all(st_->conns_m);  // then each conn's m, as cut_sessions takes them
    for (const auto& c : st_->conns) {
      std::lock_guard lock(c->m);
      if (c->has_device && !c->is_owner) out.push_back(c->device);  // the desktop that claimed it is no phone
    }
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::vector<server::device_usage> server::usage() const {
  std::map<std::array<std::uint8_t, 32>, device_usage> by;
  std::lock_guard all(st_->conns_m);
  for (const auto& [key, t] : st_->ended_usage) {
    auto& u = by[key];
    u.device = key;
    u.read += t.first;
    u.written += t.second;
  }
  for (const auto& c : st_->conns) {
    if (c->is_owner) continue;
    std::lock_guard lock(c->m);
    const auto r = c->bytes_read.load(std::memory_order_relaxed);
    const auto w = c->bytes_written.load(std::memory_order_relaxed);
    if (!c->has_device && r == 0 && w == 0) continue;  // never admitted, or nothing of it to count
    auto& u = by[c->device];
    u.device = c->device;
    u.read += r;
    u.written += w;
    if (c->has_device) {
      if (!u.connected || c->since_unix < u.since_unix) u.since_unix = c->since_unix;
      // Home beats the internet beats the relay: the best way it is connected now.
      if (!u.connected || static_cast<int>(c->via) < static_cast<int>(u.via)) u.via = c->via;
      u.connected = true;
    }
  }
  std::vector<device_usage> out;
  out.reserve(by.size());
  for (auto& [k, u] : by) out.push_back(u);
  return out;
}

server::state::lists server::state::read_lists() {
  // Both read under the lock every change in this process takes, so a move
  // between them is never seen half done from here.
  std::lock_guard lock(devices_m);
  lists out;
  out.devices = known::load(*store);
  out.grants_ok = grants::load(*store, out.limited);
  return out;
}

const char* server::state::verdict(const lists& l, const conn& c, std::int64_t t) const {
  const bool unlimited = std::any_of(l.devices.begin(), l.devices.end(), [&](const known::device& d) { return d.key == c.device; });
  const grants::grant* g = nullptr;
  if (l.grants_ok) {
    for (const auto& x : l.limited) {
      if (x.key == c.device) g = &x;
    }
  }
  if (!l.grants_ok && !unlimited) return "revoked";  // a grants list that cannot be read keeps nobody on it
  if (!g && unlimited) {
    // Made unlimited while connected: it reconnects so its caps lose the limit.
    return c.grant ? "folders-changed" : nullptr;
  }
  if (!g) return "revoked";
  if (g->expired(t)) return "expired";
  // Its limit changed (an extension, other folders, or a limit on an unlimited
  // phone): it reconnects and is told the one it has now. "folders-changed" is
  // what every app already answers by reconnecting.
  if (!c.grant || g->roots != c.grant->roots || g->albums != c.grant->albums || g->expires != c.grant->expires) {
    return "folders-changed";
  }
  return nullptr;
}

void server::state::cut_unpaired() {
  auto l = read_lists();
  const auto t = now();
  // The cuts wait on sockets, so they happen with no lock held; each conn is
  // kept alive by its reference here, and its channel is set only once.
  std::vector<std::pair<std::shared_ptr<conn>, const char*>> cut;
  const auto decide = [&](const lists& with) {
    cut.clear();
    std::lock_guard all(conns_m);
    for (auto& c : conns) {
      std::lock_guard lock(c->m);
      if (!c->has_device || !c->ch || c->is_owner) continue;
      if (const char* why = verdict(with, *c, t)) cut.emplace_back(c, why);
    }
  };
  decide(l);
  // `driftwire serve` on the command line writes the two lists from another
  // process: a revoke seen there is read again before it cuts anyone.
  if (std::any_of(cut.begin(), cut.end(), [](const auto& x) { return std::strcmp(x.second, "revoked") == 0; })) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    l = read_lists();
    decide(l);
  }
  {
    std::lock_guard all(conns_m);
    std::erase_if(cut, [](auto& x) {
      std::lock_guard lock(x.first->m);
      if (!x.first->has_device) return true;  // gone meanwhile
      x.first->has_device = false;
      return false;
    });
  }
  for (auto& [c, why] : cut) {
    if (std::strcmp(why, "expired") == 0) n_expired.fetch_add(1);
    (void)c->ch->cancel(kCancelWaitMs, why);
  }
}

void server::state::trash_loop() {
  std::int64_t last_day = std::numeric_limits<std::int64_t>::min(), last_days = 0;
  std::unique_lock lock(trash_m);
  while (!stopping.load()) {
    const std::int64_t days = cfg()->trash_days;
    const std::int64_t today = now() / 86400 - (now() % 86400 < 0 ? 1 : 0);
    if (days != 0 && (today != last_day || days != last_days)) {
      lock.unlock();
      (void)empty_old_trash(days);
      lock.lock();
      last_day = today;
    }
    last_days = days;
    trash_cv.wait_for(lock, trash_check, [&] { return stopping.load() || trash_poke; });
    trash_poke = false;
  }
}

std::uint64_t server::state::empty_old_trash(std::int64_t days) {
  std::uint64_t files = 0;
  const auto all = cfg();
  for (const auto& r : all->roots) {
    if (stopping.load()) break;
    // A folder whose drive is gone is left alone: its trash is not there to empty.
    if (root_present && !root_present(r)) continue;
    const auto st = io::stat_beneath(r.path, "");
    if (!st || !st->is_directory) continue;
    const auto done = trash::empty(r, days, now(), &book);
    if (const auto doc = json::parse(done.second, 2)) files += static_cast<std::uint64_t>(doc->integer("count").value_or(0));
  }
  return files;
}

void server::state::watch_loop() {
  std::unique_lock lock(watch_m);
  while (!stopping.load()) {
    watch_cv.wait_for(lock, std::chrono::milliseconds(kDevicesRecheckMs), [&] { return stopping.load(); });
    if (stopping.load()) return;
    lock.unlock();
    cut_unpaired();
    lock.lock();
  }
}

result<std::unique_ptr<server>> server::start(const options& o) {
  if (!o.store || o.cfg.roots.empty()) return err(status::invalid_arg);
  if (sodium_init() < 0) return err(status::internal);
  auto key = o.store->get(kAccessKeyName);
  if (!key || key->size() != 32) return err(status::not_found);
  std::unique_ptr<server> srv(new server());
  srv->st_ = std::make_unique<state>();
  state& st = *srv->st_;
  st.cfg_now = std::make_shared<const config>(o.cfg);
  st.service_name = o.cfg.name;
  st.claimable = o.claimable;
  st.lan_only = o.lan_only;
  st.own_network = o.own_network;
  st.save_config = o.save_config;
  st.may_write_override = o.may_write;
  st.book.may_write = [](const std::array<std::uint8_t, 32>&) { return true; };  // each session asks its grant
  st.book.free_bytes = o.free_bytes;
  st.book.who.stamp = o.stamp_file;
  {
    // The paired list is read again at most every few seconds for a name (a claims answer and a
    // delivery each want one).
    struct names {
      std::mutex m;
      std::chrono::steady_clock::time_point read{};
      std::vector<known::device> devices;
    };
    auto cache = std::make_shared<names>();
    secrets::store* store = o.store;
    st.book.name_of = [cache, store](const std::array<std::uint8_t, 32>& device) {
      std::lock_guard lock(cache->m);
      const auto t = std::chrono::steady_clock::now();
      if (cache->read == std::chrono::steady_clock::time_point{} || t - cache->read > std::chrono::seconds(5)) {
        cache->devices = known::load(*store);
        cache->read = t;
      }
      for (const auto& d : cache->devices) {
        if (d.key == device) return d.name;
      }
      return std::string();
    };
  }
  st.devices_lock = o.devices_lock;
  st.now_unix = o.now_unix;
  st.now_steady = o.now_steady;
  st.min_answer_gap = std::chrono::milliseconds(std::max(0, o.min_answer_gap_ms));
  if (o.trash_check_ms > 0) st.trash_check = std::chrono::milliseconds(o.trash_check_ms);
  st.store = o.store;
  st.loopback_only = o.loopback_only;
  st.max_sessions = o.max_sessions;
  st.max_per_device = o.max_per_device;
  st.max_pending = o.max_pending;
  st.per_minute = o.per_minute;
  st.limits = source_limit(o.per_minute, std::chrono::minutes(1), kLimitSources);
  st.block_limits = source_limit(o.per_minute > INT_MAX / 4 ? INT_MAX : o.per_minute * 4, std::chrono::minutes(1), kLimitSources);
  st.per_source_pending = o.per_source_pending;
  st.per_block_pending = o.per_block_pending;
  std::memcpy(st.access_key.data(), key->data(), 32);
  sodium_memzero(key->data(), key->size());
  // Read, never made here: a key that cannot be read (its mode changed by a
  // restore, say) must not be replaced, or every phone that pinned it is lost.
  auto identity = o.store->get(known::kIdentityName);
  if (!identity || identity->size() != st.identity.size()) return err(status::not_found);
  std::memcpy(st.identity.data(), identity->data(), st.identity.size());
  sodium_memzero(identity->data(), identity->size());
  crypto_scalarmult_base(st.identity_public.data(), st.identity.data());
  net::reserve_sockets(kReserveSockets);
  const bool want_udp = o.udp && !o.lan_only;
  std::shared_ptr<udp_hub> udp_first;  // the UDP side, when it chose the port number
  if (o.make_listener) {
    st.listen = o.make_listener();
  } else {
    // Any port: the UDP side picks it and TCP takes the same number. Windows reserves
    // blocks of UDP ports of its own (Hyper-V's excluded port ranges), and it hands out
    // TCP ports in turn, so a TCP port chosen first can land in such a block again and
    // again, and the service then offers no UDP. The hub says nothing until on_open
    // below. TCP that will not take the number tries again; after that, TCP first.
    for (int tries = 0; want_udp && o.cfg.port == 0 && !st.listen && tries < 16; ++tries) {
      auto hub = udp_hub::open(0, o.loopback_only);
      if (!hub) break;
      if (auto l = net::listen_internet((*hub)->port(), o.loopback_only, kBacklog)) {
        st.listen = std::move(*l);
        udp_first = std::move(*hub);
      }
    }
    if (!st.listen) {
      auto l = net::listen_internet(o.cfg.port, o.loopback_only, kBacklog);
      if (!l) return err(l.error());
      st.listen = std::move(*l);
    }
  }
  st.port = st.listen->port();
  // Everything a session or the relay thread reads, set before either starts.
  st.relay_connect = o.relay_connect;
  st.before_gather = o.before_gather;
  st.root_present = o.root_present;
  st.albums = o.albums;
  st.copy_moves = o.copy_moves;
  st.during_copy = o.during_copy;
  st.storage = o.storage;
  st.conv = o.converter;
  st.thumb_maker = o.thumbs;
  st.vpn_offered = o.vpn && !o.lan_only;
  st.vpn_tweak = o.vpn_tweak;
  if (want_udp) {
    // The same port number over UDP; one another program holds leaves TCP alone, as before.
    // Handed its sessions here, after everything a session reads is set: a datagram may
    // start one at once.
    auto hub = udp_first ? result<std::shared_ptr<udp_hub>>(std::move(udp_first)) : udp_hub::open(st.port, o.loopback_only);
    if (hub) {
      st.udp = std::move(*hub);
      st.udp->on_open([&st](std::unique_ptr<link> l, const net::endpoint& from) {
        const auto a = net::parse_address(from.address);
        if (!a || st.stopping.load()) return;  // dropped: the stream closes
        st.n_accepted.fetch_add(1);
        st.admit(std::move(l), source_of(*a), block_of(*a), *a, false, {}, true);
      });
    }
  }
  st.acceptor = std::thread([&st] { st.accept_loop(); });
  st.watcher = std::thread([&st] { st.watch_loop(); });
  st.trasher = std::thread([&st] { st.trash_loop(); });  // at start, then once a day
  if (!o.lan_only) st.relayer = std::thread([&st] { st.relay_loop(); });  // the nearby one never waits at a relay
  if (st.vpn_offered && o.cfg.vpn_port != 0) {
    std::lock_guard vl(st.vpn_m);
    (void)st.apply_vpn_locked(o.cfg.vpn_port);  // a port taken: off until the owner turns it on again
  }
  return srv;
}

std::uint16_t server::port() const noexcept { return st_->port; }

std::vector<root_config> server::roots() const { return st_->cfg()->roots; }

counters server::stats() const noexcept {
  counters c;
  c.accepted = st_->n_accepted.load();
  c.over_limit = st_->n_over.load();
  c.bad_hello = st_->n_hello.load();
  c.no_key = st_->n_key.load();
  c.replayed = st_->n_replay.load();
  c.not_paired = st_->n_unpaired.load();
  c.paired = st_->n_paired.load();
  c.bad_codes = st_->n_bad_codes.load();
  c.sessions = st_->n_sessions.load();
  c.evicted = st_->n_evicted.load();
  c.wrong_passphrase = st_->n_wrong_pass.load();
  c.unlocks = st_->n_unlocks.load();
  c.remote_unlocks = st_->n_remote_unlocks.load();
  c.expired = st_->n_expired.load();
  c.relayed = st_->n_relayed.load();
  c.punched = st_->n_punched.load();
  c.udp = st_->n_udp.load();
  return c;
}

// ---- the person's own relay (docs/plans/nas-relay.md) ----------------------------------------

namespace {

constexpr int kRelayConnectMs = 5000;
constexpr int kRelayHandshakeMs = 10000;
constexpr int kRelayFirstBytesMs = 20000;
constexpr int kRelayPollMs = 5000;

// A link another thread can shut down while this one reads it.
class shared_link final : public link {
 public:
  explicit shared_link(std::shared_ptr<link> inner) : inner_(std::move(inner)) {}
  expected write_all(std::span<const std::uint8_t> b) override { return inner_->write_all(b); }
  result<std::size_t> read_some(std::span<std::uint8_t> into, int timeout_ms) override {
    return inner_->read_some(into, timeout_ms);
  }
  void shutdown() noexcept override { inner_->shutdown(); }
  transport via() const noexcept override { return inner_->via(); }

 private:
  std::shared_ptr<link> inner_;
};

std::string token_hex(const std::array<std::uint8_t, 16>& t) {
  char hex[33];
  sodium_bin2hex(hex, sizeof hex, t.data(), t.size());
  return std::string(hex, 32);
}

}  // namespace

// One paired device's waiter: registered under its token, registered again
// every kReregisterMs (ahead of NATs that drop an idle connection), and on a
// pair its link is admitted as any connection is. Backs off to a minute.
void server::state::wait_at_relay(waiter& w, const std::string& relay_key) {
  const auto stopped = [&] { return stopping.load() || w.stop.load(); };
  std::string host;
  std::uint16_t relay_port = 0;
  if (!parse_relay_address(w.relay, host, relay_port)) return;  // set_relay refuses these; a hand-edited serve.json waits nowhere
  const auto t = relay_token(access_key, w.device);
  relay::token tok{};
  std::memcpy(tok.data(), t.data(), tok.size());
  int backoff_ms = 1000;
  const auto rest = [&](int ms) {
    std::unique_lock lock(relay_m);
    relay_cv.wait_for(lock, std::chrono::milliseconds(ms), [&] { return stopped(); });
  };
  const auto connect = [&]() -> result<std::unique_ptr<link>> {
    if (relay_connect) return relay_connect(host, relay_port, kRelayConnectMs);
    for (const auto& a : net::resolve(host)) {
      if (auto c = net::connect(net::endpoint{net::address_text(a), relay_port}, kRelayConnectMs)) return std::move(*c);
    }
    return err(status::io);
  };
  // The link goes in shared, so stop() can shut it from its thread.
  const auto watched = [&](std::unique_ptr<link> l) -> std::unique_ptr<link> {
    auto shared = std::shared_ptr<link>(std::move(l));
    {
      std::lock_guard lock(w.live_m);
      w.live = shared;
    }
    if (stopped()) shared->shutdown();
    return std::make_unique<shared_link>(std::move(shared));
  };
  const auto unwatch = [&] {
    std::lock_guard lock(w.live_m);
    w.live.reset();
  };
  while (!stopped()) {
    auto l = connect();
    auto reg = l ? relay::register_waiter(watched(std::move(*l)), tok, relay_key, kRelayHandshakeMs)
                 : result<std::unique_ptr<relay::waiting>>(err(l.error()));
    if (!reg) {
      rest(backoff_ms);
      backoff_ms = std::min(backoff_ms * 2, 60000);
      continue;
    }
    backoff_ms = 1000;
    if (const expected paired = relay::wait_paired(**reg, relay::kReregisterMs, stopped); !paired) {
      continue;  // time to register again, or the server dropped it: a fresh wait
    }
    // Handed on once the sender has spoken: one that paired and went quiet is not one.
    auto first = relay::first_bytes((*reg)->release(), kRelayFirstBytesMs, stopped, "relay");
    unwatch();  // the connection's now: stop() cuts it as any other
    if (!first || stopped()) continue;
    n_relayed.fetch_add(1);
    admit(std::move(*first), "relay:" + token_hex(t), std::string(), net::address{}, true, w.device);
  }
  unwatch();
}

// ---- a direct path after the relay (docs/plans/nas-relay.md §9) --------------------------------

// This side's candidates at the rendezvous port: its own network's addresses,
// and its public side as the person's relay sees it (kAsk from that port).
std::vector<candidate> server::state::gather_candidates(net::tcp_rendezvous& rz) {
  std::vector<candidate> out;
  const std::uint16_t here = rz.port();
  if (loopback_only) {
    out.push_back({"127.0.0.1", here});
  } else {
    for (const auto& a : net::local_addresses()) {
      if (out.size() >= kMaxCandidates - 1) break;
      out.push_back({net::address_text(a), here});
    }
  }
  std::string host;
  std::uint16_t relay_port = 0;
  if (parse_relay_address(cfg()->relay, host, relay_port)) {
    std::vector<net::endpoint> relay_at;
    if (const auto a = net::parse_address(host)) {
      relay_at.push_back({net::address_text(*a), relay_port});
    } else if (const auto found = net::resolve(host); !found.empty()) {
      relay_at.push_back({net::address_text(found.front()), relay_port});
    }
    if (!relay_at.empty()) {
      // Short: the relay answered this service a moment ago.
      if (auto l = rz.next(relay_at, 1500)) {
        if (auto said = relay::ask_seen(**l, 1500)) {
          const bool known = std::any_of(out.begin(), out.end(), [&](const candidate& c) {
            return c.address == said->address && c.port == said->port;
          });
          if (!known && out.size() < kMaxCandidates) out.push_back({said->address, said->port});
        }
        (*l)->shutdown();
      }
    }
  }
  return out;
}

namespace {

constexpr auto kPunchCooldown = std::chrono::seconds(30);  // per device, between asks
constexpr int kMaxPunchLinks = 8;                          // connections one punch admits at most

}  // namespace

std::optional<std::pair<end_code, std::string>> server::state::upgrade(conn& c, std::uint32_t id, std::string_view request) {
  std::vector<net::endpoint> peers;
  for (const auto& t : parse_candidates(request)) {
    if (usable_candidate(t, loopback_only)) peers.push_back({t.address, t.port});
  }
  if (peers.empty()) return std::make_pair(end_code::bad_request, std::string());
  std::array<std::uint8_t, 32> device{};
  {
    std::lock_guard lock(c.m);
    if (!c.has_device) return std::make_pair(end_code::refused, std::string());
    device = c.device;
  }
  auto opened = net::open_rendezvous(loopback_only);
  if (!opened) return std::make_pair(end_code::error, std::string());
  std::shared_ptr<net::tcp_rendezvous> rz(std::move(*opened));
  // The slot first, under the lock (no two asks pass the caps together), with
  // its port, so stop() cuts the gathering too.
  punch* slot = nullptr;
  {
    std::lock_guard lock(punch_m);
    std::erase_if(punches, [](punch& p) {
      if (!p.done->load()) return false;
      if (p.t.joinable()) p.t.join();
      return true;
    });
    const auto now = clock::now();
    std::erase_if(punch_last, [&](const auto& e) { return now - e.second > kPunchCooldown; });
    if (stopping.load() || punches.size() >= kMaxPunches || punch_last.count(device) != 0 ||
        std::any_of(punches.begin(), punches.end(), [&](const punch& p) { return p.device == device; })) {
      return std::make_pair(end_code::too_many, std::string());
    }
    punch_last[device] = now;
    slot = &punches.emplace_back();
    slot->device = device;
    slot->rz = rz;
  }
  // The connection outlives the thread's use of it (its channel is never reset).
  std::shared_ptr<conn> self;
  {
    std::lock_guard lock(conns_m);
    for (const auto& x : conns) {
      if (x.get() == &c) self = x;
    }
  }
  std::lock_guard lock(punch_m);
  if (stopping.load() || !self) {
    punches.remove_if([&](const punch& p) { return &p == slot; });
    return std::make_pair(end_code::refused, std::string());
  }
  try {
    slot->t = std::thread([this, rz, peers, device, id, self, done = slot->done] {
      try {
        // Gathered here, off the session's reader; the answer goes on the session's channel
        // (any thread), then the punch.
        if (before_gather) before_gather();
        const auto mine = gather_candidates(*rz);
        if (stopping.load() || !self->ch->send(msg::stream_end, encode_end(id, end_code::ok, candidates_json(mine, "")))) {
          rz->shutdown();
          done->store(true);
          return;
        }
        // Every connection the punch makes is admitted (a few at most): where
        // more than one path opens, the two sides may hold different ones, and
        // the handshake the phone runs picks the real one; the rest say nothing
        // and close at the hello's limit.
        const auto until = clock::now() + std::chrono::milliseconds(kPunchMs);
        for (int n = 0; n < kMaxPunchLinks && !stopping.load(); ++n) {
          const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - clock::now()).count();
          if (left <= 0) break;
          auto l = rz->next(peers, static_cast<int>(left));
          if (!l) break;
          if (stopping.load()) break;
          admit(std::move(*l), "punch:" + key_hex(device).substr(0, 16), std::string(), net::address{}, true, device);
        }
      } catch (...) {
      }
      rz->shutdown();
      done->store(true);
    });
  } catch (...) {
    punches.remove_if([&](const punch& p) { return &p == slot; });
    return std::make_pair(end_code::error, std::string());
  }
  return std::nullopt;
}

void server::state::stop_punches() {
  std::list<punch> gone;
  {
    std::lock_guard lock(punch_m);
    for (auto& p : punches) p.rz->shutdown();
    gone.swap(punches);
  }
  for (auto& p : gone) {
    if (p.t.joinable()) p.t.join();
  }
}

void server::state::stop_waiters() {
  {
    std::lock_guard lock(relay_m);  // a waiter between its check and its wait still sees it
    for (auto& w : waiters) w->stop.store(true);
  }
  relay_cv.notify_all();
  for (auto& w : waiters) {
    std::lock_guard lock(w->live_m);
    if (w->live) w->live->shutdown();
  }
}

void server::state::relay_loop() {
  while (!stopping.load()) {
    const std::string relay = cfg()->relay;
    std::string key;
    if (!relay.empty()) {
      if (auto k = store->get(kRelayKeyName)) key.assign(k->begin(), k->end());
    }
    std::array<std::uint8_t, 16> key_id{};
    crypto_generichash(key_id.data(), key_id.size(), reinterpret_cast<const unsigned char*>(key.data()), key.size(), nullptr, 0);
    std::vector<std::array<std::uint8_t, 32>> want;
    std::string relay_host;
    std::uint16_t relay_port = 0;
    // A serve.json edited by hand to an address that is not one: no waiters (set_relay refuses these).
    if (!relay.empty() && key.size() >= relay::kMinKeyChars && parse_relay_address(relay, relay_host, relay_port)) {
      // An expired guest's time is up: its slot goes to a phone that can still get in.
      std::vector<grants::grant> limited;
      (void)grants::load(*store, limited);
      const std::int64_t t = now();
      for (const auto& d : known::load(*store)) {
        if (want.size() >= static_cast<std::size_t>(kMaxRelayWaiters)) break;
        const auto g = std::find_if(limited.begin(), limited.end(), [&](const grants::grant& x) { return x.key == d.key; });
        if (g != limited.end() && g->expired(t)) continue;
        want.push_back(d.key);
      }
    }
    // A device gone (revoked: its waiter goes at once), or the relay or its key changed.
    bool stopped_some = false;
    {
      std::lock_guard lock(relay_m);
      for (auto& w : waiters) {
        if (w->relay != relay || w->key_id != key_id || std::find(want.begin(), want.end(), w->device) == want.end()) {
          if (!w->stop.exchange(true)) stopped_some = true;
        }
      }
    }
    relay_cv.notify_all();
    if (stopped_some) {
      for (auto& w : waiters) {
        if (!w->stop.load()) continue;
        std::lock_guard lock(w->live_m);
        if (w->live) w->live->shutdown();
      }
    }
    for (auto it = waiters.begin(); it != waiters.end();) {
      // Stopped, or ended by itself (an address it cannot use, an error): reaped.
      if ((*it)->done.load()) {
        if ((*it)->t.joinable()) (*it)->t.join();
        it = waiters.erase(it);
      } else {
        ++it;
      }
    }
    for (const auto& d : want) {
      const bool running = std::any_of(waiters.begin(), waiters.end(), [&](const auto& w) {
        return !w->stop.load() && w->device == d && w->relay == relay && w->key_id == key_id;
      });
      if (running) continue;
      auto w = std::make_unique<waiter>();
      w->device = d;
      w->relay = relay;
      w->key_id = key_id;
      waiter* raw = w.get();
      try {
        raw->t = std::thread([this, raw, key] {
          try {
            wait_at_relay(*raw, key);
          } catch (...) {
          }
          raw->done.store(true);
        });
      } catch (...) {
        continue;  // no thread: tried again at the next look
      }
      waiters.push_back(std::move(w));
    }
    sodium_memzero(key.data(), key.size());
    std::unique_lock lock(relay_m);
    relay_cv.wait_for(lock, std::chrono::milliseconds(kRelayPollMs), [&] { return stopping.load() || relay_poke; });
    relay_poke = false;
  }
  stop_waiters();
  for (auto& w : waiters) {
    if (w->t.joinable()) w->t.join();
  }
  waiters.clear();
}

std::array<std::uint8_t, 32> claim_key(std::string_view token_hex) {
  static const unsigned char label[] = "mediaviewer.driftwire.claim.v1";
  std::array<std::uint8_t, 32> k{};
  crypto_generichash(k.data(), k.size(), reinterpret_cast<const unsigned char*>(token_hex.data()), token_hex.size(), label, sizeof label - 1);
  return k;
}

bool server::state::apply_vpn_locked(std::uint16_t want) {
  // Already listening for that port: left as it is, so asking for the code again
  // never cuts a laptop's open forwards.
  if (vpn_relay && want != 0 && want == vpn_asked) return true;
  vpn_relay.reset();  // its destructor stops it, and its forwards with it
  vpn_asked = 0;
  if (want == 0 || stopping.load()) return false;
  auto v = store->get(kVpnKeyName);
  if (!v || v->size() < relay::kMinKeyChars) return false;
  relay::server::options ro;
  ro.key.assign(v->begin(), v->end());
  sodium_memzero(v->data(), v->size());
  ro.port = want;
  ro.loopback_only = loopback_only;
  // The web-site look beside it (docs/plans/vpn-stealth.md), on the next port,
  // self-signed: the code the owner copies points at it.
  ro.tls_port = static_cast<std::uint16_t>(want < 65535 ? want + 1 : want - 1);
  // All traffic, never into the home's networks, nor to the home's outside
  // address (the router's, which hairpins to its forwarded ports): the
  // outside name as the owner's desktop last set it, looked up as it changes.
  relay::vpn_host_defaults(ro);
  ro.forward_refused = [this, name = std::string(), check = std::function<bool(const net::address&)>(),
                        m = std::make_shared<std::mutex>()](const net::address& a) mutable {
    std::string now;
    if (const auto c = cfg(); c && !c->public_name.empty()) {
      std::uint16_t p = 0;
      if (!parse_relay_address(c->public_name, now, p)) now.clear();
    }
    std::function<bool(const net::address&)> f;
    {
      std::lock_guard lock(*m);
      if (now != name) {
        name = now;
        check = relay::refuse_name_addresses(now);
      }
      f = check;
    }
    return f && f(a);
  };
  if (vpn_tweak) vpn_tweak(ro);
  auto r = relay::server::start(ro);
  if (!r && ro.tls_port != 0) {
    ro.tls_port = 0;  // no TLS in this build, or its port taken: the plain relay rather than none
    r = relay::server::start(ro);
  }
  sodium_memzero(ro.key.data(), ro.key.size());
  if (!r) return false;
  vpn_relay = std::move(*r);
  vpn_asked = want;
  return true;
}

bool server::replace_config(config next) {
  if (next.roots.empty()) return false;
  auto made = std::make_shared<const config>(std::move(next));
  std::lock_guard lock(st_->cfg_m);
  st_->cfg_now = std::move(made);
  return true;
}

void server::set_converter(std::shared_ptr<convert::service> c) {
  std::lock_guard lock(st_->conv_m);
  st_->conv = std::move(c);
}

void server::set_thumbs(std::shared_ptr<thumbs::service> t) {
  std::lock_guard lock(st_->conv_m);
  st_->thumb_maker = std::move(t);
}

void server::recheck_devices() noexcept {
  try {
    st_->forget_write_access();  // a revoked device's next change (or a copy's next file) is refused
    st_->cut_unpaired();
  } catch (...) {
  }
}

void server::stop() noexcept {
  if (!st_ || st_->stopping.exchange(true)) return;
  st_->watch_cv.notify_all();
  if (st_->listen) st_->listen->shutdown();  // a start that failed has none
  if (st_->udp) st_->udp->on_open(nullptr);  // no new stream; the ones running end below
  if (st_->acceptor.joinable()) st_->acceptor.join();
  if (st_->watcher.joinable()) st_->watcher.join();
  {
    std::lock_guard lock(st_->trash_m);  // no lost wakeup for the trash's thread
  }
  st_->trash_cv.notify_all();
  if (st_->trasher.joinable()) st_->trasher.join();
  {
    std::lock_guard lock(st_->relay_m);  // no lost wakeup for the relay thread or a waiter
  }
  st_->relay_cv.notify_all();
  if (st_->relayer.joinable()) st_->relayer.join();
  {
    std::lock_guard vl(st_->vpn_m);
    st_->vpn_relay.reset();
  }
  st_->stop_punches();
  std::vector<std::shared_ptr<conn>> live;
  {
    std::lock_guard lock(st_->conns_m);
    for (auto& c : st_->conns) live.push_back(c);
  }
  for (auto& c : live) {
    c->l->shutdown();  // a handshake still in progress returns
    std::lock_guard lock(c->m);
    if (c->ch) c->ch->shutdown();
  }
  std::list<std::shared_ptr<conn>> all;
  {
    std::lock_guard lock(st_->conns_m);
    all.swap(st_->conns);
  }
  for (auto& c : all) {
    if (c->t.joinable()) c->t.join();
  }
  if (st_->udp) st_->udp->stop();
}

server::~server() { stop(); }

namespace {

constexpr std::size_t kPairCodeRow = 8 + 32;  // expiry, code_hash

std::int64_t row_expiry(const std::uint8_t* row) noexcept {
  std::uint64_t v = 0;
  for (int i = 7; i >= 0; --i) v = (v << 8) | row[i];
  return static_cast<std::int64_t>(v);
}

// The stored rows still in date; an unreadable value is an empty list only
// when it is absent (a value that is there and bad is refused by the caller).
std::vector<std::uint8_t> live_rows(secrets::store& store, std::int64_t now_unix, bool* bad = nullptr) {
  std::vector<std::uint8_t> kept;
  if (bad) *bad = false;
  if (!store.exists(kPairCodesName)) return kept;
  auto got = store.get(kPairCodesName);
  if (!got || got->size() % kPairCodeRow != 0) {
    if (bad) *bad = true;
    return kept;
  }
  for (std::size_t at = 0; at < got->size(); at += kPairCodeRow) {
    if (row_expiry(got->data() + at) > now_unix) kept.insert(kept.end(), got->begin() + static_cast<std::ptrdiff_t>(at), got->begin() + static_cast<std::ptrdiff_t>(at + kPairCodeRow));
  }
  sodium_memzero(got->data(), got->size());
  return kept;
}

}  // namespace

std::string issue_pair_code(secrets::store& store, std::int64_t seconds, std::int64_t now_unix) {
  if (sodium_init() < 0 || seconds <= 0) return {};
  bool bad = false;
  auto rows = live_rows(store, now_unix, &bad);
  if (bad) return {};
  std::array<std::uint8_t, 16> raw{};
  randombytes_buf(raw.data(), raw.size());
  char hex[33];
  sodium_bin2hex(hex, sizeof hex, raw.data(), raw.size());
  std::string code(hex);
  sodium_memzero(raw.data(), raw.size());
  const auto h = code_hash(code);
  const auto expiry = static_cast<std::uint64_t>(now_unix + seconds);
  for (int i = 0; i < 8; ++i) rows.push_back(static_cast<std::uint8_t>(expiry >> (8 * i)));
  rows.insert(rows.end(), h.begin(), h.end());
  if (rows.size() > kPairCodesKept * kPairCodeRow) rows.erase(rows.begin(), rows.end() - static_cast<std::ptrdiff_t>(kPairCodesKept * kPairCodeRow));
  if (!store.put(kPairCodesName, rows)) return {};
  return code;
}

bool redeem_pair_code(secrets::store& store, std::string_view code, std::int64_t now_unix) {
  if (code.empty() || code.size() > kMaxPairCodeBytes || sodium_init() < 0) return false;
  bool bad = false;
  auto rows = live_rows(store, now_unix, &bad);
  if (bad) return false;
  const auto h = code_hash(code);
  for (std::size_t at = 0; at < rows.size(); at += kPairCodeRow) {
    if (sodium_memcmp(rows.data() + at + 8, h.data(), h.size()) == 0) {
      rows.erase(rows.begin() + static_cast<std::ptrdiff_t>(at), rows.begin() + static_cast<std::ptrdiff_t>(at + kPairCodeRow));
      return store.put(kPairCodesName, rows);
    }
  }
  return false;
}

bool set_up(secrets::store& store, std::array<std::uint8_t, 32>& identity_public, std::array<std::uint8_t, 32>& access_key,
            bool& made) {
  if (sodium_init() < 0) return false;
  made = false;
  // Something there that cannot be used is not "nothing yet".
  const auto unusable = [&store](const char* name) {
    if (!store.exists(name)) return false;
    auto v = store.get(name);
    const bool bad = !v || v->size() != 32;
    if (v) sodium_memzero(v->data(), v->size());
    return bad;
  };
  if (unusable(known::kIdentityName) || unusable(kAccessKeyName)) return false;
  bool kept = false;
  auto identity = known::identity(&store, kept);
  if (!kept) return false;
  crypto_scalarmult_base(identity_public.data(), identity.data());
  sodium_memzero(identity.data(), identity.size());
  auto existing = store.get(kAccessKeyName);
  if (existing && existing->size() == access_key.size()) {
    std::memcpy(access_key.data(), existing->data(), access_key.size());
    sodium_memzero(existing->data(), existing->size());
    return true;
  }
  randombytes_buf(access_key.data(), access_key.size());
  if (!store.put(kAccessKeyName, access_key)) return false;
  auto back = store.get(kAccessKeyName);
  if (!back || back->size() != access_key.size()) return false;
  sodium_memzero(back->data(), back->size());
  made = true;
  return true;
}

}  // namespace mv::driftwire::serve
