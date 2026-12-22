// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// What `driftwire serve` and its clients say (docs/design/28 "The NAS
// service"), apart from sockets so it is tested and fuzzed on its own. The
// message ids are in wire.h (25 and up, only on a library channel).
//
// After ident the client sends serve_hello: the protocol it speaks and the
// operations it can use. The service answers serve_caps: the same, cut to what
// both have. Neither ever sends an operation the other did not list, because a
// peer ends the link on a message id it does not know; an unknown operation
// name inside a request is answered end_code::unsupported instead.
//
// A stream carries one operation. The client picks its id, opens it with a
// credit (bytes the service may send), and tops that up as it consumes; the
// service sends at most what it has been given, in chunks of at most
// kInteractiveChunk, so a seek is never behind more than one small chunk per
// stream. stream_cancel ends one between chunks.
//
// Paths: a root id from the service's own list, plus a relative path that
// passes safe_relative(). Nothing absolute ever crosses, and no message says
// where a named folder is on the NAS. Portable (D9): no socket, no OS header.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "wire/lock_pin.h"
#include <vector>

#include "wire/wire.h"
#include "core/result.h"

namespace mv::driftwire::serve {

// Bumped only for a change an older peer cannot ignore; an older peer's
// behaviour is kept for as long as `kMinVersion` says.
inline constexpr std::uint32_t kVersion = 1;
inline constexpr std::uint32_t kMinVersion = 1;

// One message's file bytes. Interactive streams (a viewer, a seek) stay small
// so that one chunk of something else is never long in front of them; bulk
// (a whole-file pull) may use the channel's full chunk.
inline constexpr std::size_t kInteractiveChunk = 64 * 1024;
inline constexpr std::size_t kBulkChunk = kChunkBytes;
inline constexpr std::size_t kDataHeaderBytes = 12;  // stream id, offset
// A request's JSON, at most (the longest legal path, in escapes, fits).
inline constexpr std::size_t kMaxRequestBytes = 8192;
// A stream's outstanding credit, at most: a client cannot have the service
// committed to more than this per stream.
inline constexpr std::uint32_t kMaxStreamCredit = 8u * 1024 * 1024;
inline constexpr std::size_t kMaxStreams = 32;   // open at once, per session
inline constexpr std::size_t kMaxRoots = 32;
inline constexpr std::size_t kMaxConfigBytes = 64 * 1024;
inline constexpr std::size_t kMaxLabelBytes = 64;
// A listing, at most (a folder bigger than this says "truncated").
inline constexpr std::size_t kMaxListBytes = 16u * 1024 * 1024;

enum class op : std::uint8_t {
  roots = 0, list = 1, stat = 2, read_range = 3, admin = 4, upgrade = 5, write = 6, convert = 7,
  mkdir = 8, move = 9, remove = 10,  // remove's wire name is "delete"
  writes_at_once = 11,
  claims = 12,
  albums = 13,  // docs/plans/albums.md §3.2
  thumb = 14,
  restore = 15,  // #832 S3: back out of the folder's trash
};
// What a phone can use to read. `admin` is apart: granted only to the owner's session.
inline constexpr std::uint32_t kAllOps = (1u << 4) - 1;
inline constexpr std::uint32_t kAdminOp = 1u << 4;
// A direct path after the relay (docs/plans/nas-relay.md §9): granted only to a
// session that came in through the relay. Asked on serve_admin's frame as
// {"do":"upgrade","candidates":[{"a","p"},...]}; answered with the service's.
inline constexpr std::uint32_t kUpgradeOp = 1u << 5;
// `write` (phone backup, docs/plans/mobile.md §10b) is apart too: granted to a
// device that may write (serve.h, may_write: its grant's backup flag), and then
// only into a backup folder, under its storage limit, creating files and never
// replacing or deleting one. A service from before 1.1 does not know the name
// and leaves it out of serve_caps, which is how a phone learns it is too old.
// Ops cross the wire by name, so this bit is this build's own.
inline constexpr std::uint32_t kWriteOp = 1u << 6;
// `convert` (docs/plans/phone-clip-convert.md) is apart as well: the service lists it only
// when it has a converter (a hardware encoder that opens) and its owner left it on. A
// phone asks for a clip it cannot play itself only when serve_caps has it.
inline constexpr std::uint32_t kConvertOp = 1u << 7;
// Changing the shared folders (docs/design/28 "Changing files"): `mkdir`, `move` and `delete`,
// for a device whose role is "change" (caps_msg::role). A service that lists any of them also
// takes `write` in every folder whose root_info.writable is true, not only in backup folders.
// An older service does not know the names and leaves them out of serve_caps: a client hides
// its Move, Rename, Delete and New folder commands when (caps.ops & kChangeOps) != kChangeOps.
// Like `write`, they are in the caps of any paired device that asked; each request checks the
// device's role again, so a "view" device is refused {"why":"not-allowed"}.
inline constexpr std::uint32_t kMkdirOp = 1u << 8;
inline constexpr std::uint32_t kMoveOp = 1u << 9;
inline constexpr std::uint32_t kDeleteOp = 1u << 10;
inline constexpr std::uint32_t kChangeOps = kMkdirOp | kMoveOp | kDeleteOp;
// `writes_at_once`: not an operation but a promise, listed with `write`: this service takes
// several writes from one device at once, an unfinished copy left empty by one cancelled as it
// opened included. One from before (2026-11-28) refused such a copy's file on every later run,
// so a phone sends one file at a time unless the service lists it.
inline constexpr std::uint32_t kWritesAtOnceOp = 1u << 11;
// `claims` (issue #818: a Mac and an iPhone backing up one library into one backup folder at once):
// a device that may write asks, before it fetches a photo from iCloud, whether another device has
// delivered it or is on it now, by Photos identity (asset_ref). The service keeps what was
// delivered (serve_who_has.h). A service that does not list it: each device backs up alone, as
// before. Asked on a stream of its own:
//   {"op":"claims","root","ask":[{"a":"<asset>","n":"<name>"},...],"drop":[...]} -> stream_end ok
//   {"claims":[{"s":"mine"} | {"s":"done","rel","size","hash","by","other":true} |
//              {"s":"busy","by"}, ...], "unstamped":N}
// one answer per ask, in order (at most kMaxClaimsAtOnce). "unstamped": copies in the folder whose
// time could not be set to when their photo was taken (tried again at every claims and write).
// A write then carries the same identity ("asset"), so its delivery is recorded under it.
inline constexpr std::uint32_t kClaimsOp = 1u << 12;
inline constexpr std::size_t kMaxClaimsAtOnce = 32;
inline constexpr std::size_t kMaxAssetBytes = 128;
// One file of a photo, as Photos knows it on every device signed in to the library: iCloud's id
// for the photo (PHCloudIdentifier) and the file's original name ("IMG_0412.HEIC").
struct asset_ref {
  std::string asset;
  std::string name;
  bool operator==(const asset_ref&) const = default;
};
struct asset_claim {
  enum class kind : std::uint8_t { mine = 0, done = 1, busy = 2 };
  kind k = kind::mine;
  std::string rel;          // done: where it is in the folder
  std::uint64_t size = 0;   // done: its size, and its hash as it was sent
  std::string hash;
  std::string by;           // done, busy: the device that sent it, or has it now ("" when not known)
  bool other = false;       // done: another device sent it (not this one, in an earlier run)
};
struct claims_reply {
  std::vector<asset_claim> answers;
  std::uint64_t unstamped = 0;
};
[[nodiscard]] std::string claims_json(const claims_reply& r);
[[nodiscard]] std::optional<claims_reply> parse_claims_json(std::string_view text, std::size_t asked);
// `albums` (docs/plans/albums.md §3.2): the library's albums. Request {"since":rev,"put":"<an
// mv::album state, as JSON text>"}; answered like `list`, the body being the album state changed
// after `since` as this device may see it, the end's "count" the service's revision. A put from a
// device that may not edit is refused {"why":"not-allowed"}. Listed only by a service that keeps
// albums; an older one leaves it out of serve_caps, and a client then shows no server albums.
inline constexpr std::uint32_t kAlbumsOp = 1u << 13;
// `thumb` (issue #835): a picture's small JPEG made on the server, so a desktop's tile costs one
// round trip of tens of KB instead of a whole original. Listed only when the service has a tile
// maker (the host's clip helper, serve_thumb.h); an older service leaves it out, and a client
// then reads the file as before. See "thumb" below.
inline constexpr std::uint32_t kThumbOp = 1u << 14;
// `restore` (#832 S3, Clear-out's Put back): a `delete` undone. Apart from kChangeOps so that
// a service from before it still changes files; a client offers Put back only when it is listed.
// Granted with kChangeOps, and checked against the device's role like them.
inline constexpr std::uint32_t kRestoreOp = 1u << 15;
inline constexpr std::size_t kMaxCandidates = 8;
inline constexpr int kPunchMs = 10000;
struct candidate {
  std::string address;  // numeric
  std::uint16_t port = 0;
};
[[nodiscard]] std::string candidates_json(const std::vector<candidate>& c, std::string_view what);
// At most kMaxCandidates numeric addresses with a port; anything else left out.
[[nodiscard]] std::vector<candidate> parse_candidates(std::string_view json);
// A candidate the service will send a SYN to: unicast and somewhere else, never
// unspecified, loopback (but for `loopback_only`, the tests: 127/8 alone),
// multicast, broadcast or link-local.
[[nodiscard]] bool usable_candidate(const candidate& c, bool loopback_only);
[[nodiscard]] const char* op_name(op o) noexcept;
[[nodiscard]] std::optional<op> parse_op(std::string_view name) noexcept;
[[nodiscard]] constexpr std::uint32_t op_bit(op o) noexcept { return 1u << static_cast<unsigned>(o); }

// A stream's last word.
enum class end_code : std::uint8_t {
  ok = 0,
  refused = 1,      // outside the named folders, or not granted
  not_found = 2,    // inside them, and not there
  unsupported = 3,  // an operation not agreed
  error = 4,        // it could not be read
  bad_request = 5,
  too_many = 6,     // kMaxStreams already open
};

// ---- writes (phone backup) -----------------------------------------------------------------
// A write stream: the client opens {"op":"write","root","rel","at","size","hash"} and the
// service answers either at once with stream_end, or with stream_credit (service to client:
// bytes it may send), then takes stream_data (client to service) at the offsets it expects,
// and tops the credit up as it writes. With every byte there it flushes, hashes what is on
// disk, and renames the file into place without replacing anything: stream_end ok
// {"name":"<rel it got>"} (" (2)" and so on for a name already taken by another file).
// A file that is already there with that name, size and hash: ok {"name","existing":true},
// at once. Refusals carry {"why":...} (kWhy* below), and "offset" carries {"have":N}: the
// bytes of this device's own unfinished copy, to go on from (`at` must equal it).
//
// `meta`: `rel` is under the folder's `.mediaviewer-phone-backup/` instead (a hidden name, so
// never reachable otherwise): any device that may write there may read and list it, and may
// write only `<its own device id>/ledger.json`, the one file the service replaces.
inline constexpr const char* kBackupMetaFolder = ".mediaviewer-phone-backup";
inline constexpr const char* kLedgerFile = "ledger.json";
inline constexpr std::uint64_t kMaxLedgerBytes = 64ull * 1024 * 1024;
inline constexpr std::uint32_t kWriteWindow = 4u * 1024 * 1024;  // credit a write stream is given at once
inline constexpr const char* kWhyNotAllowed = "not-allowed";  // not a backup folder, or this device may not write
inline constexpr const char* kWhyLimit = "limit";              // past the folder's storage limit
inline constexpr const char* kWhyFull = "full";                // the volume would keep less than the reserve
inline constexpr const char* kWhyOffset = "offset";            // `at` is not where its copy ends
inline constexpr const char* kWhyHash = "hash";                // what reached the disk is not what was sent
inline constexpr const char* kWhyBusy = "busy";                // this device is already writing that name
inline constexpr const char* kWhyName = "name";                // a name too long to keep beside its unfinished copy
inline constexpr const char* kWhyOffline = "offline";          // the folder is not there now (a drive unplugged)
inline constexpr std::size_t kMaxWriteName = 200;              // bytes of the last part of `rel`

// ---- changing the shared folders (kChangeOps) ----------------------------------------------
// Each answers once, with stream_end (no credit, no data):
//   {"op":"mkdir","root","rel"}: makes the folder and any missing above it.
//       ok {"name":rel}, or ok {"name":rel,"existing":true} for a folder already there.
//   {"op":"move","root","rel","to_root","to_rel"}: a file or a folder, within one folder or
//       into another this device may change. Never replaces: a taken `to_rel` is refused
//       {"why":"exists"} (pick another name). The folders above `to_rel` are made. On one
//       volume a rename; across volumes a copy into a hidden name beside the destination,
//       every file's hash checked, renamed into place, and only then the source removed.
//       ok {"name":to_rel}.
//   {"op":"delete","root","rel"}: nothing is destroyed. The file or folder is moved into the
//       folder's hidden trash on the same volume, as `<kTrashFolder>/<YYYY-MM-DD>/<rel>`
//       (numbered " (2)" when that is taken), so its old place is kept in its name. Nothing
//       empties the trash; its owner does, on the host. ok {"trash":"<YYYY-MM-DD>/<rel>"}.
//   {"op":"restore","root","rel","to_rel"}: `rel` is a delete's "trash" answer, in `root`'s
//       trash; it is moved back to `to_rel` in the same folder (the folders above it made).
//       Never replaces: a taken `to_rel` is {"why":"exists"}. Only a rename on the trash's
//       own volume. ok {"name":to_rel}.
// Refusals: refused with {"why"} (kWhyNotAllowed: not "change", or a folder never changed
// (the Catalogue); kWhyPath: the folder itself, a hidden or unsafe name, a folder moved into
// itself; kWhyExists; kWhyBusy: another request is on that name now; kWhyName; kWhyLimit and
// kWhyFull, for what a move would add); not_found (with {"why":"offline"} when the folder's
// drive is gone); error for a failure of the disk.
inline constexpr const char* kTrashFolder = ".mediaviewer-trash";
inline constexpr const char* kWhyPath = "path";      // the folder itself, a hidden or unsafe name, a folder into itself
inline constexpr const char* kWhyExists = "exists";  // the destination is taken (never replaced)
// The 16 hex digits a device's files are known by in a backup folder: its unfinished
// copies and its ledger. The first 8 bytes of BLAKE2b-256 over its public key.
[[nodiscard]] std::string device_folder_id(const std::array<std::uint8_t, 32>& device_public);

// ---- serve_hello and serve_caps ------------------------------------------------------------
struct hello_msg {
  std::uint32_t version = 0;
  std::uint32_t min_version = 0;
  std::uint32_t ops = 0;  // op_bit()s; names this build does not know are ignored
};
[[nodiscard]] std::string hello_json(std::uint32_t ops);
[[nodiscard]] std::optional<hello_msg> parse_hello(std::string_view json);

struct caps_msg {
  std::uint32_t version = 0;
  std::uint32_t ops = 0;
  std::uint32_t chunk = 0;
  std::uint32_t bulk_chunk = 0;
  // To the owner's session alone (docs/plans/nas-owner-and-guests.md §4.1):
  // what this service can do beyond the operations, and its passphrase
  // ("set", "none", "broken"). Empty from a service older than that.
  std::vector<std::string> features;
  std::string passphrase;
  // To a device with a limit: when it ends (unix seconds on the service's
  // clock, 0: never) and whether it sees only some folders.
  bool has_grant = false;
  std::int64_t grant_expires = 0;
  bool grant_scoped = false;
  // The device's role (self-host-users-smb.md §9): "view", "change" or "admin"; "" from a
  // service older than roles (treat as "change" for a paired device: it could write).
  std::string role;
  // Why this device was not given the admin op it asked for (kCapsAdminRefused; remote-admin.md
  // "Why a computer is refused"): "not-computer" (paired as a phone, or before the service kept
  // its computers), "limited" (an end date or only some folders), "guest" (a guest code). Only
  // what the device knows of its own pairing. "" when given, not asked, or from an older service.
  std::string admin_refused;
  // The server's combined drives, when they are not healthy (docs/plans/self-host-drives.md §4):
  // "degraded", "rebuilding", "offline" or "failing"; "" from a service with none, or from one
  // older than that.
  std::string storage;
  // Where the service is now (kCapsAddresses), each "host:port": its address on its own network,
  // its public name (a DuckDNS name and the router's port) and the person's relay. "" for one it
  // has none of, and all "" from a service older than this. A paired device keeps what it has for
  // an empty one; the Noise handshake pins the service's key, so an address can only ever lead
  // back to this service.
  std::string local, public_name, relay;
  // The UDP port that also takes sessions (kCapsUdp, over udp_hub's stream): 0 from a service that
  // takes none, or one older than that. The same address as the TCP route the session came by.
  std::uint16_t udp = 0;
  // A computer at home (self-host-users-smb.md §12): its own login to the server's LAN SMB share,
  // once the server's elevated step made its account. "" otherwise, and from an older service.
  // Wiped with the message; the client mounts with it and keeps it nowhere.
  std::string share_user, share_password;
  // The library's owner asks every phone to lock the app with Face ID or its passcode
  // (kCapsLock; docs/plans/mobile.md §12). false from a service older than that.
  bool lock = false;
  // With it, the library's lock PIN as a verifier (kCapsLockPin; wire/lock_pin.h): a phone that
  // cannot use Face ID, and an Apple TV, open the library with the PIN. nullopt when the owner set
  // none, and from a service or desktop older than that.
  std::optional<lock_pin::verifier> lock_pin;
  ~caps_msg();
  caps_msg() = default;
  caps_msg(const caps_msg&) = default;
  caps_msg(caps_msg&&) = default;
  caps_msg& operator=(const caps_msg&) = default;
  caps_msg& operator=(caps_msg&&) = default;
};
inline constexpr const char* kCapsRole = "role";
inline constexpr const char* kCapsAdminRefused = "admin_refused";
inline constexpr const char* kCapsUdp = "udp";
inline constexpr const char* kCapsLock = "lock";
inline constexpr const char* kCapsLockPin = "lock_pin";  // a lock_pin verifier, with "lock" only
inline constexpr const char* kCapsShare = "share";  // {"user","password"}
inline constexpr const char* kCapsAddresses = "addresses";  // {"local","public","relay"}, each optional
// The longest address a caps or serve.json carries.
inline constexpr std::size_t kMaxAddressBytes = 255;  // as the pairing code's
// One of the words above.
[[nodiscard]] bool is_storage_word(std::string_view word) noexcept;
// What the phone says for it ("Your server's mirror lost a drive. …"); "" for none.
[[nodiscard]] const char* storage_words(std::string_view word) noexcept;
// `owner_fields`: members appended to the object as they are (the owner's
// "features" and "passphrase"), or empty.
[[nodiscard]] std::string caps_json(std::uint32_t version, std::uint32_t ops, std::string_view owner_fields = {});
[[nodiscard]] std::optional<caps_msg> parse_caps(std::string_view json);

// ---- serve_pair ----------------------------------------------------------------------------
// A single-use code, redeemed once by a device the service has not seen (the message
// itself is below, with the claim and the owner's requests).
inline constexpr std::size_t kMaxPairCodeBytes = 128;

// ---- stream_open ---------------------------------------------------------------------------
// No time given: a write's `taken`.
inline constexpr std::int64_t kNoTime = INT64_MIN;
// What a `taken` may be: the year 1601 (the first a Windows file can carry) to the end of 9999.
inline constexpr std::int64_t kMinTaken = -11644473600LL;
inline constexpr std::int64_t kMaxTaken = 253402300799LL;

struct open_request {
  std::uint32_t id = 0;
  op kind = op::roots;
  std::string root;
  std::string rel;           // may be empty: the root itself
  std::uint64_t at = 0;      // read_range
  std::uint64_t length = 0;  // read_range: UINT64_MAX means to the end
  std::uint32_t credit = 0;  // the first credit
  bool bulk = false;
  // write
  std::uint64_t size = 0;    // the whole file
  std::string hash;          // its BLAKE3, 64 lowercase hex digits
  bool meta = false;         // rel is under kBackupMetaFolder
  // When the photo was taken, in seconds since 1970 (kNoTime: not said). The file is stamped
  // with it once it is whole. A service from before this reads past it.
  std::int64_t taken = kNoTime;
  // The photo's identity (kClaimsOp's asset_ref::asset; the name is rel's last part): its delivery
  // is recorded under it. "" for none. A service from before this reads past it.
  std::string asset;
  // claims: what is asked about, and this device's own claims it gives up
  std::vector<asset_ref> asks;
  std::vector<asset_ref> drops;
  // convert: -1 for the plan, else the segment (0 .. plan.segments - 1)
  std::int64_t segment = -1;
  // move: where to
  std::string to_root;
  std::string to_rel;
  // albums: the revision the device has, and its changes (an mv::album state's JSON text, "" none)
  std::int64_t since = 0;
  std::string put;
  // thumb: the longest edge wanted (kMinThumbEdge .. kMaxThumbEdge)
  std::uint32_t edge = 0;
};
[[nodiscard]] std::vector<std::uint8_t> encode_open(const open_request& r);
// nullopt: not a well-formed request at all. A name this build does not know
// as an operation is reported through `unknown_op`, so it can be answered
// end_code::unsupported on that stream rather than ending the link.
[[nodiscard]] std::optional<open_request> parse_open(std::span<const std::uint8_t> body, bool& unknown_op);

// ---- the fixed frames ----------------------------------------------------------------------
[[nodiscard]] std::vector<std::uint8_t> encode_credit(std::uint32_t id, std::uint32_t bytes);
struct credit_msg {
  std::uint32_t id = 0;
  std::uint32_t bytes = 0;
};
[[nodiscard]] std::optional<credit_msg> parse_credit(std::span<const std::uint8_t> body) noexcept;
[[nodiscard]] std::vector<std::uint8_t> encode_cancel(std::uint32_t id);
[[nodiscard]] std::optional<std::uint32_t> parse_cancel(std::span<const std::uint8_t> body) noexcept;

// `out` is grown to hold the header, the bytes follow it there.
void put_data_header(std::span<std::uint8_t, kDataHeaderBytes> out, std::uint32_t id, std::uint64_t offset) noexcept;
struct data_msg {
  std::uint32_t id = 0;
  std::uint64_t offset = 0;
  std::span<const std::uint8_t> bytes;
};
[[nodiscard]] std::optional<data_msg> parse_data(std::span<const std::uint8_t> body) noexcept;

[[nodiscard]] std::vector<std::uint8_t> encode_end(std::uint32_t id, end_code code, std::string_view json = {});
struct end_msg {
  std::uint32_t id = 0;
  end_code code = end_code::error;
  std::string_view json;
};
[[nodiscard]] std::optional<end_msg> parse_end(std::span<const std::uint8_t> body) noexcept;

// ---- the results, in stream_end's JSON or (list) the stream's bytes ------------------------
struct root_info {
  std::string id;
  std::string label;
  bool backup = false;    // a backup folder (1.1)
  // This device may change files here now (write, and with kChangeOps mkdir, move, delete).
  // A service before kChangeOps sends it only on a backup folder (where it meant "may back
  // up here"); `backup` still says which folders are those.
  bool writable = false;
  // Its folder is not there right now (an external drive unplugged, a share
  // not mounted): listed so the phone keeps it, every request on it answers
  // not_found with {"why":"offline"} until it is back. Sent only when true.
  bool offline = false;
};
[[nodiscard]] std::string roots_json(std::span<const root_info> roots);
[[nodiscard]] std::optional<std::vector<root_info>> parse_roots(std::string_view json);

struct stat_info {
  std::uint64_t size = 0;
  std::int64_t mtime = 0;
  bool dir = false;
  // A backup folder's own stat (rel empty): its storage limit, what is in it, and
  // what may still be written before either the limit or the volume's reserve.
  bool has_space = false;
  std::uint64_t limit = 0, used = 0, room = 0;
};
[[nodiscard]] std::string stat_json(const stat_info& s);
[[nodiscard]] std::optional<stat_info> parse_stat(std::string_view json);

struct list_entry {
  std::string name;
  std::uint64_t size = 0;
  std::int64_t mtime = 0;
  bool dir = false;
};
// One line of a listing, its newline included.
[[nodiscard]] std::string list_line(const list_entry& e);
// A whole listing's bytes (a line that is not one fails the whole).
[[nodiscard]] std::optional<std::vector<list_entry>> parse_listing(std::string_view lines);

// ---- convert (docs/plans/phone-clip-convert.md) --------------------------------------------
// {"op":"convert","root","rel","seg":-1}: the plan, in stream_end ok. {"seg":k,"credit"}:
// segment k as MPEG-TS (H.264, AAC), stream_data then stream_end ok {"sent"}, as read_range;
// its bytes begin once the server has it. A file it cannot convert: unsupported
// {"why":"not-a-clip"}; the converter gone or turned off since the caps: unsupported {"why":"off"}.
inline constexpr std::int64_t kMaxConvertSegments = 1 << 20;  // 48 days of 4 s segments
inline constexpr const char* kWhyNotAClip = "not-a-clip";
inline constexpr const char* kWhyConvertOff = "off";
struct convert_plan {
  std::int64_t duration_ms = 0;
  // Every segment's length but the last's, which runs to the end (a tail too short to stand
  // alone joins it: segments is ceil(duration / segment_ms) or one fewer).
  std::uint32_t segment_ms = 0;
  std::uint32_t segments = 0;
  std::uint32_t width = 0, height = 0;  // the converted picture's
};
[[nodiscard]] std::string convert_plan_json(const convert_plan& p);
[[nodiscard]] std::optional<convert_plan> parse_convert_plan(std::string_view json);

// ---- thumb (issue #835) --------------------------------------------------------------------
// {"op":"thumb","root","rel","edge":512,"credit"}: a JPEG of the file whose longest edge is at
// most `edge` (never enlarged), as stream_data then stream_end ok {"sent"}, as read_range. It
// is made on the server (its own decoders, out of process) and kept in its cache, so the next
// ask is a file read. A file it cannot make one of (a clip, a document, a damaged picture):
// unsupported {"why":"not-a-picture"}; the maker gone since the caps: unsupported {"why":"off"}.
// A hidden or escaping `rel` is refused before any file is looked at, as every request is.
inline constexpr std::uint32_t kMinThumbEdge = 32;
inline constexpr std::uint32_t kMaxThumbEdge = 1024;
inline constexpr std::uint32_t kDefaultThumbEdge = 512;
inline constexpr std::uint64_t kMaxThumbBytes = 4ull << 20;  // a made JPEG past this is not one
inline constexpr const char* kWhyNotAPicture = "not-a-picture";

// ---- pairing, claiming and the owner's requests -------------------------------------------
// A single-use pairing code: 32 lowercase hex digits.
inline constexpr std::size_t kPairCodeChars = 32;
inline constexpr std::size_t kMaxPairCodes = 8;     // waiting at once
inline constexpr std::int64_t kMaxPairTtlMs = 600000;

// serve_pair: the code the QR carried and what the phone calls itself.
[[nodiscard]] std::string pair_json(std::string_view code, std::string_view name);
// `kind`: kDeviceDesktop for a desktop opening the folders (it starts as
// "can view files"); "" for a phone. A service from before this ignores it.
inline constexpr const char* kDeviceDesktop = "desktop";
[[nodiscard]] std::string pair_json(std::string_view code, std::string_view name, std::string_view kind);
struct pair_msg {
  std::string code;
  std::string name;
  std::string kind;  // "" or kDeviceDesktop
};
[[nodiscard]] std::optional<pair_msg> parse_pair(std::string_view json);

// serve_admin's frame: u32 stream, then the JSON of the request.
[[nodiscard]] std::vector<std::uint8_t> encode_admin(std::uint32_t id, std::string_view json);
struct admin_msg {
  std::uint32_t id = 0;
  std::string_view json;
};
[[nodiscard]] std::optional<admin_msg> parse_admin(std::span<const std::uint8_t> body) noexcept;

// ---- the service's configuration (a file the desktop writes at setup) ----------------------
struct root_config {
  std::string id;     // opaque: 16 lowercase hex digits (valid_id)
  std::string label;  // shown by the client; never the path
  std::string path;   // absolute, on the NAS; never sent
  // A backup folder (1.1): phones may create files here, never past `limit`
  // bytes in it (kNoLimit: no limit of its own), and never leaving the volume
  // less than `reserve` free.
  bool backup = false;
  std::uint64_t limit = 0;
  std::uint64_t reserve = 0;
  // Self-hosting (docs/plans/self-hosted.md §6), set by `driftwire host share`:
  // `mount`, the folder is a mount point (POSIX: on another device than its
  // parent), so an unmounted one left as an empty folder reads offline;
  // `volume`, on Windows the volume's GUID path ("\\?\Volume{...}\"), so a
  // drive whose letter changed is found again. Neither is ever sent.
  bool mount = false;
  std::string volume{};
};
struct config {
  std::uint16_t port = 0;
  std::string name;  // the service's name, as the client's ident shows it
  std::vector<root_config> roots;
  // The person's own relay server, "host:port" ("" for none): the service
  // waits there for its paired phones (docs/plans/nas-relay.md). Its key is in
  // the secret store (kRelayKeyName), never here.
  std::string relay;
  // Where paired devices find the service ("host:port", "" for none), as the owner's desktop last
  // set them (serve_admin set_addresses): sent in every session's caps, so a device paired before
  // a DuckDNS name or a new LAN address learns it without pairing again.
  std::string local, public_name;
  // The VPN (docs/design/28 "The NAS as a VPN host"): the port this service's
  // own relay listens on to forward its owner's laptop traffic out (0: off).
  // Its key is in the secret store (kVpnKeyName), never here.
  std::uint16_t vpn_port = 0;
  // Phones must lock the app (Face ID or the phone's passcode) to open this library, as the
  // owner set it (serve_admin set_phone_lock): sent in every paired device's caps (kCapsLock).
  bool phone_lock = false;
  // The library's lock PIN, as the owner's desktop made its verifier (set_phone_lock "pin"):
  // sent with kCapsLock as kCapsLockPin. Never without phone_lock; nullopt for none.
  std::optional<lock_pin::verifier> phone_lock_pin;
  // A shared folder's trash empties itself (#834, serve_admin set_trash_days): every day folder
  // this many days old or more is deleted for good, at the service's start and once a day.
  // 0: never (the default); the owner chooses 30, 90 or 365.
  std::int64_t trash_days = 0;
};

// What a paired device's waiter at the relay is called: BLAKE2b-128 keyed by
// the library access key over a label and the device's public key. The relay
// sees an opaque token per phone; only a holder of the access key can name one.
[[nodiscard]] std::array<std::uint8_t, 16> relay_token(const std::array<std::uint8_t, 32>& access_key,
                                                       const std::array<std::uint8_t, 32>& device_public);
// The relay's "host:port" (a name, an IPv4 address or "[IPv6]:port"), split;
// false for anything else (no port, port 0, spaces or control characters).
[[nodiscard]] bool parse_relay_address(std::string_view address, std::string& host, std::uint16_t& port);

// Connecting a computer to a VPN host in one step (docs/design/28 "Connect to
// a VPN host"): the host's relay line "host:port#KEY" (what `driftwire host vpn
// on` prints, and the NAS's VPN answers) as a code to copy,
// "mediaviewer://relay#host:port#KEY". It holds the relay's key.
inline constexpr std::string_view kRelayCodePrefix = "mediaviewer://relay#";
// The same with the relay's web-site look (docs/plans/vpn-stealth.md): the port
// is the look's (443 outside), and the laptop reaches it with TLS and the knock
// ("mediaviewer://relay-tls#host:443#KEY").
inline constexpr std::string_view kRelayTlsCodePrefix = "mediaviewer://relay-tls#";
[[nodiscard]] std::string relay_connect_code(std::string_view relay_line, bool tls = false);
// The relay line in a pasted code, or in a bare line ("host:port#KEY"), spaces
// and a trailing newline around it allowed; nullopt for anything else (no port,
// a key shorter than the relay takes, a second '#', spaces inside). `tls`
// (optional): whether it was the web-site look's code (a bare line never is).
[[nodiscard]] std::optional<std::string> parse_relay_connect_code(std::string_view text, bool* tls = nullptr);
// {"port":N,"name":"...","roots":[{"id","label","path"}],"relay"?,"local"?,"public"?} (each "host:port"). `any_port`: port 0
// is accepted (the OS picks; the test build only): a service needs a fixed one. `no_roots`: a
// config with no folders yet is accepted (`driftwire host`, which serves nothing until one is
// shared); the service itself needs one.
[[nodiscard]] result<config> parse_config(std::string_view json, bool any_port = false, bool no_roots = false);
// The same, written ("backup":{"limit","reserve"} only on a backup folder).
[[nodiscard]] std::string config_json(const config& c);
// The free space a backup folder keeps when the owner sets none.
inline constexpr std::uint64_t kDefaultReserve = 1ull << 30;
// A backup folder's `limit` when it has none of its own: only the reserve
// stops phones. INT64_MAX, not 0: 0 already means "nothing may be written"
// to every server and card, and a server from before reads this as a limit
// no folder reaches, so old and new agree. `driftwire host share --backup`
// has written it since slice 6.
inline constexpr std::uint64_t kNoLimit = 0x7fff'ffff'ffff'ffffull;
[[nodiscard]] constexpr bool no_limit(std::uint64_t limit) noexcept { return limit >= kNoLimit; }

}  // namespace mv::driftwire::serve
