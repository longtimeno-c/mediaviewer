// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Collections (docs/plans/albums.md): the ONE type for every named, ordered set of items the app
// shows as a whole: an owner's album, and the sets the app suggests (a trip, On this day, a
// person, a place, an event, recent highlights). Owner decision 2026-12-14: albums, trips and On
// this day share this type. This module owns it, its storage, its sync and the keep / dismiss
// transitions; the timeline work (#814, #815) produces trips and On this day as suggestions
// through it, and Local search produces the rest. A collection holds references to items, never
// a copy or a move. Timeline buckets (year, month, day) are not collections.
//
// The same model holds this computer's own collections, a paired server's (synced between the
// Mac, the PC and every paired phone) and the phone's view of them. It is a state-based merge
// (docs/plans/albums.md §4): every field an edit can change is a register stamped with a hybrid
// logical clock, and two copies merge by keeping, per register, the later stamp. Merging is
// commutative, associative and idempotent. Nothing is lost to a merge: removing an item or
// deleting a collection sets a flag, which a later edit can clear again.
//
// A suggestion is NOT stored while it is only offered: producers recompute it whenever they like.
// Only the owner's answer is stored: keep (a kept collection with the suggestion's items) or
// dismiss (a dismissed record with no items). Both carry the suggestion's stable id
// (suggestion_id), so a recomputed suggestion with that id is never offered again (pending()).
//
// Pure C++: no file, clock or network here, so the desktop, the server and the phone all build
// it. Portable (D9).
#pragma once

#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mv::album {

inline constexpr int kFormat = 1;
// Generous limits that keep one album's state small enough to send whole.
inline constexpr std::size_t kMaxAlbums = 4096;
inline constexpr std::size_t kMaxEntries = 100000;  // per album, removed ones included
inline constexpr std::size_t kMaxNameBytes = 256;

// ---- the clock ---------------------------------------------------------------------------

// A hybrid logical clock stamp: wall milliseconds, a counter for edits in the same millisecond
// (or a clock behind one already seen), and the device that made it (a tie-break, never 0-length
// in a real stamp). Ordered as a tuple.
struct stamp {
  std::int64_t ms = 0;
  std::uint32_t n = 0;
  std::string dev;
  friend auto operator<=>(const stamp&, const stamp&) = default;
  friend bool operator==(const stamp&, const stamp&) = default;
  [[nodiscard]] bool zero() const noexcept { return ms == 0 && n == 0 && dev.empty(); }
};

class clock {
 public:
  explicit clock(std::string device) : dev_(std::move(device)) {}
  // A stamp later than every stamp made or observed here.
  [[nodiscard]] stamp tick(std::int64_t now_ms);
  // A merged-in copy's stamps: later ticks come after them, whatever this machine's clock says.
  void observe(const stamp& s) noexcept;
  [[nodiscard]] const std::string& device() const noexcept { return dev_; }
  [[nodiscard]] const stamp& last() const noexcept { return last_; }

 private:
  std::string dev_;
  stamp last_;
};

template <typename T>
struct reg {
  T v{};
  stamp at;
  // Takes `o` when it is later. Equal stamps carry equal values (one edit), so ties keep ours.
  bool merge(const reg& o) {
    if (o.at > at) {
      *this = o;
      return true;
    }
    return false;
  }
};

// ---- what an album refers to ---------------------------------------------------------------

enum class source : std::uint8_t {
  file = 0,    // a file on this computer: `path` absolute
  photos = 1,  // an Apple Photos library item: `path` is its local identifier
  server = 2,  // a paired server's item: `library` its library id, `path` "<root id>/<relative>"
};

struct item_ref {
  source src = source::file;
  std::string library;  // server: the library id; else ""
  std::string path;
  std::uint64_t size = 0;      // 0: unknown
  std::int64_t taken_at = 0;   // capture time as the index stores it (wall seconds); 0: unknown
  std::string print;           // fingerprint (fingerprint.h), 64 hex; "": unknown
  // Two refs are the same item when their fingerprints match, else when source, library and
  // path do. Used to keep an item once per album.
  [[nodiscard]] std::string identity() const;
  friend bool operator==(const item_ref&, const item_ref&) = default;
};

// "<root id>/<relative>" for a server item, and back. nullopt for a path with no root.
[[nodiscard]] std::string server_path(std::string_view root_id, std::string_view relative);
[[nodiscard]] std::optional<std::pair<std::string, std::string>> split_server_path(std::string_view path);

// ---- what a collection is ------------------------------------------------------------------

// yyyymmdd, as timeline.h's day_key (20240614); 0: none.
using day_key = std::int32_t;

// Fixed when a collection is made. Spelt in files and JSON as kind_name() gives.
enum class kind : std::uint8_t {
  album = 0,        // the owner's own
  trip = 1,         // timeline (#815): days away from home
  on_this_day = 2,  // timeline (#815): the same day in an earlier year
  person = 3,       // Local search: a person, or a group of people, over time
  place = 4,        // Local search: a place visited again and again
  event = 5,        // Local search: a dense burst at one place on one day
  highlights = 6,   // Local search: recent best, without screenshots, receipts, near-duplicates
};
inline constexpr int kKinds = 7;
[[nodiscard]] const char* kind_name(kind k) noexcept;  // "album", "trip", "on-this-day", ...
[[nodiscard]] std::optional<kind> kind_of(std::string_view name) noexcept;

// Who made it. Fixed when it is made.
enum class origin : std::uint8_t { owner = 0, app = 1 };

// The owner's answer. An owner's album is kept from the start. A suggestion only reaches the
// state when the owner answers it.
enum class decision : std::uint8_t { suggested = 0, kept = 1, dismissed = 2 };
[[nodiscard]] const char* decision_name(decision s) noexcept;  // "suggested", "kept", "dismissed"

// ---- the state ---------------------------------------------------------------------------

struct entry {
  std::string id;      // made once when the item is added: 16 hex
  item_ref ref;        // fixed at add, except that a fingerprint, size or capture time missing
                       // at add may be filled in later (fill_ref)
  stamp added;
  reg<bool> present;   // false: removed
  reg<std::string> pos;  // order key (between())
};

struct collection {
  std::string id;      // 32 hex: random for an owner's album, suggestion_id() for the app's
  stamp created;
  // Fixed when it is made (the app's: what its id was derived from).
  enum kind kind = kind::album;
  enum origin origin = origin::owner;
  day_key first = 0, last = 0;  // inclusive; 0: none (an album's dates come from its items)
  std::string place;            // a place label ("Lisbon"); "" none
  std::vector<std::string> people;  // person keys, sorted; empty none
  // What the owner can change.
  reg<std::string> name;
  reg<std::string> cover;  // an entry id; "" or a removed one: the first item
  reg<bool> deleted;
  reg<std::string> state;  // decision_name(): "kept" or "dismissed" once stored
  reg<bool> pinned;        // pinned to the top of the Collections view
  reg<std::string> rank;   // order key among collections in that view (between()); "" by name
  // Kept in step with a folder (owner, 2026-12-14): while `folder` is set the collection shows
  // what is in that folder now (and in its subfolders with `subfolders`), read when it is opened,
  // and its own entries are kept but not shown; items cannot be added, removed or reordered.
  // Clearing it (follow_folder(.., "")) snapshots the folder into the entries first.
  reg<std::string> folder;  // the folder's openable path; "" not linked
  reg<bool> subfolders;
  std::map<std::string, entry> entries;
  [[nodiscard]] bool follows_folder() const noexcept { return !folder.v.empty(); }
  [[nodiscard]] enum decision answer() const noexcept;
};

struct state {
  std::map<std::string, collection> collections;
};

// ---- order keys ----------------------------------------------------------------------------

// A key strictly between `a` and `b` ("" for no bound) over the digits 0-9a-z, so an item can be
// moved without renumbering the others. Prefers short keys.
[[nodiscard]] std::string between(std::string_view a, std::string_view b);

// ---- suggestions ---------------------------------------------------------------------------

// What a producer offers: never stored until the owner answers it.
struct suggestion {
  enum kind kind = kind::trip;
  day_key first = 0, last = 0;
  // Part of the id, so it must not change when a name does: a trip's is its median's whole-degree
  // cell, "38,-10" (floor of lat, floor of lon); On this day and kinds without a place: "".
  // The name shown goes in `name`, never here.
  std::string place;
  std::vector<std::string> people;  // person keys: part of the id
  std::string name;                 // "Lisbon, 3–7 May 2026"
  std::string reason;               // "42 photos in Lisbon, 3 to 7 May, with two people you've named"
  std::vector<item_ref> items;      // in order
  std::size_t cover = 0;            // index into items
};

// The stable id of a suggestion: the same kind, dates, place and people give the same id on every
// device and every recomputation, so a dismissed one stays dismissed and a kept one is not offered
// again. 32 hex: two FNV-1a 64-bit hashes (offset bases 0xcbf29ce484222325 and
// 0x84222325cbf29ce4, prime 0x100000001b3) of the UTF-8 text
//   "mv.collection.v1|<kind_name>|<first>|<last>|<place>|<people sorted, joined by ','>"
// written as two 16-digit lowercase hex numbers, first hash first. Any platform can compute it.
[[nodiscard]] std::string suggestion_id(enum kind k, day_key first, day_key last, std::string_view place,
                                        std::vector<std::string> people);
[[nodiscard]] std::string suggestion_id(const suggestion& s);

// The suggestions not yet answered on this state (no collection with their id, kept, dismissed
// or deleted), in the order given.
[[nodiscard]] std::vector<suggestion> pending(const state& s, std::vector<suggestion> offered);

// ---- edits -------------------------------------------------------------------------------

// Each edit takes a stamp from the editing device's clock and changes only the registers it
// names, so it merges with anything another device did. They return false (and change nothing)
// for an unknown album or entry, or an argument outside the limits.
struct editor {
  state& s;
  clock& c;
  std::int64_t now_ms;
  std::function<std::string(std::size_t hex_digits)> random_hex;  // ids

  // The new album's id; "" when the name is empty or too long, or at kMaxAlbums.
  std::string create(std::string_view name);
  bool rename(std::string_view album, std::string_view name);
  bool remove_album(std::string_view album);
  bool restore_album(std::string_view album);
  // Appends each item not already in the album (by identity; a removed entry of the same item is
  // brought back at the end). Returns the entry ids, in order, of every item given (existing ones
  // included); empty on failure.
  std::vector<std::string> add(std::string_view album, const std::vector<item_ref>& items);
  bool remove(std::string_view album, const std::vector<std::string>& entries);
  // Moves `entry` to just before `before` ("" : to the end).
  bool move(std::string_view album, std::string_view entry, std::string_view before);
  bool set_cover(std::string_view album, std::string_view entry);
  bool set_pinned(std::string_view album, bool pinned);
  // Keeps the collection in step with `folder` ("" : stops, after the caller has snapshotted the
  // folder with add()). False for an unknown or unanswered collection.
  bool follow_folder(std::string_view album, std::string_view folder, bool subfolders);
  // Moves a collection to just before `before` in the Collections view ("" : to the end).
  bool move_collection(std::string_view album, std::string_view before);

  // The owner keeps a suggestion: a kept collection of the app's with its id, name, items and
  // cover. Its id; "" when it has no items, or was already answered (then nothing changes).
  std::string keep(const suggestion& s);
  // The owner dismisses it: a dismissed record with its id and no items, never offered again.
  // False when it was already answered.
  bool dismiss(const suggestion& s);
};

// Fills in what an entry's reference lacked (a fingerprint, size or capture time) without a new
// stamp: such facts describe the same file, so every copy may learn them and merge keeps any.
// True when it changed something.
bool fill_ref(entry& e, const item_ref& known);

// This computer's own albums only (never synced): the file was found at `path` (resolve's
// `moved`), so the entry points there from now on. No stamp: a fact about the same file.
void repoint(entry& e, std::string_view path);

// Erases albums deleted, and entries removed, with no edit for `keep_ms` (30 days), so the state
// does not grow for ever. Every copy compacts by the same rule; a copy that still holds an erased
// album merges it back only if it was edited later, which `keep_ms` makes vanishingly rare.
inline constexpr std::int64_t kKeepDeletedMs = 30ll * 24 * 3600 * 1000;
std::size_t compact(state& s, std::int64_t now_ms, std::int64_t keep_ms = kKeepDeletedMs);

// ---- merging -----------------------------------------------------------------------------

struct merge_report {
  std::vector<std::string> changed;  // album ids `into` changed for
};
// `into` takes every later register in `from`. Entries and albums only one side has are copied.
merge_report merge(state& into, const state& from);
// The newest stamp anywhere in `s`, for a clock to observe after a merge.
[[nodiscard]] stamp newest(const state& s);
// The albums of `s` with any stamp after `since`, whole, for sending only what changed.
[[nodiscard]] state changed_since(const state& s, const stamp& since);
// `delta` as puts of at most `max_bytes` of JSON each (a server caps one request): whole albums
// where they fit, several to a put; a bigger album as its header with as many entries as fit, in
// as many puts as it takes. Merging a part is sound (each entry and register merges alone), so the
// pieces may arrive in any order. Empty for an empty delta.
[[nodiscard]] std::vector<std::string> put_pieces(const state& delta, std::size_t max_bytes);

// ---- reading -------------------------------------------------------------------------------

// The album's items in order: present entries by (pos, id), an item at most once (its first
// entry). Deleted albums still list (for Recently deleted).
[[nodiscard]] std::vector<const entry*> ordered(const collection& a);
// Live collections (kept, not deleted), for the Collections view: pinned first, then by rank,
// then by name (case-insensitive), then id.
[[nodiscard]] std::vector<const collection*> live(const state& s);
[[nodiscard]] std::vector<const collection*> deleted(const state& s);
// The entry the album shows as its cover: the chosen one while present, else the first.
[[nodiscard]] const entry* cover_of(const collection& a);
// The same, but with no cover chosen (or the chosen one removed) the first item `avoid` does not
// refuse, else the first: #833, a picture blurred for sensitive content stands for an album only
// when the owner chose it or every item is one. `avoid` may be empty (cover_of above).
[[nodiscard]] const entry* cover_of(const collection& a, const std::function<bool(const item_ref&)>& avoid);
[[nodiscard]] const collection* find(const state& s, std::string_view id);

// ---- the file format ---------------------------------------------------------------------

// {"format":1,"collections":[{id,created,kind,origin,first,last,place,people,name,cover,deleted,
//  state,pinned,rank,entries:[...]}]} with every stamp. A
// reader refuses another format's file (nullopt) rather than guess. Unknown keys are ignored, so
// a later version can add fields an older one carries along untouched only if it re-reads them;
// it does not (stated in docs/plans/albums.md §6).
[[nodiscard]] std::string encode(const state& s);
[[nodiscard]] std::optional<state> decode(std::string_view text);

// ---- finding the file again ----------------------------------------------------------------

enum class presence : std::uint8_t {
  here = 0,     // at the path it was added at
  moved = 1,    // found elsewhere by its fingerprint (`path` is where)
  missing = 2,  // not found: shown as missing, never dropped
  remote = 3,   // a Photos or server item this resolver cannot check
};

struct candidate {
  std::string path;
  std::uint64_t size = 0;
  std::int64_t taken_at = 0;
};

struct resolver {
  // The file's size, nullopt when there is no file at `path`.
  std::function<std::optional<std::uint64_t>(const std::string& path)> size_of;
  // The file's fingerprint (fingerprint.h); "" when it cannot be read.
  std::function<std::string(const std::string& path)> print_of;
  // Files the index knows with this size (it records size and capture time for every item, so a
  // renamed or moved file is among them); may be empty when no index is installed.
  std::function<std::vector<candidate>(std::uint64_t size)> same_size;
};

struct resolved {
  presence where = presence::missing;
  std::string path;  // here / moved: the file to open
};

// A file entry: its path when the file there is still the same one (same size, and same
// fingerprint when one was recorded), else the index's files of that size whose fingerprint
// matches (capture time first narrows them), else missing. Photos and server refs are `remote`.
[[nodiscard]] resolved resolve(const item_ref& ref, const resolver& r);

}  // namespace mv::album
