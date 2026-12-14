// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Albums (docs/plans/albums.md): a named, ordered list of references to items, never a copy or a
// move. The same model holds this computer's own albums, a paired server's (synced between the
// Mac, the PC and every paired phone) and the phone's view of them.
//
// The model is a state-based merge (docs/plans/albums.md §4): every field an edit can change is a
// register stamped with a hybrid logical clock, and two copies merge by keeping, per register, the
// later stamp. Merging is commutative, associative and idempotent, so it does not matter which
// device syncs first, how often, or whether a copy was already merged. Nothing is ever lost to a
// merge: removing an item or deleting an album sets a flag, which a later edit can clear again.
//
// Pure C++: no file, clock or network here (the caller gives the time and does the I/O), so the
// desktop, the server and the phone all build it. Portable (D9).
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

// ---- the state ---------------------------------------------------------------------------

struct entry {
  std::string id;      // made once when the item is added: 16 hex
  item_ref ref;        // fixed at add, except that a fingerprint, size or capture time missing
                       // at add may be filled in later (fill_ref)
  stamp added;
  reg<bool> present;   // false: removed
  reg<std::string> pos;  // order key (between())
};

struct album {
  std::string id;      // 32 hex
  stamp created;
  reg<std::string> name;
  reg<std::string> cover;  // an entry id; "" or a removed one: the first item
  reg<bool> deleted;
  std::map<std::string, entry> entries;
};

struct state {
  std::map<std::string, album> albums;
};

// ---- order keys ----------------------------------------------------------------------------

// A key strictly between `a` and `b` ("" for no bound) over the digits 0-9a-z, so an item can be
// moved without renumbering the others. Prefers short keys.
[[nodiscard]] std::string between(std::string_view a, std::string_view b);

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

// ---- reading -------------------------------------------------------------------------------

// The album's items in order: present entries by (pos, id), an item at most once (its first
// entry). Deleted albums still list (for Recently deleted).
[[nodiscard]] std::vector<const entry*> ordered(const album& a);
// Live albums (not deleted) ordered by name, case-insensitive, then id.
[[nodiscard]] std::vector<const album*> live(const state& s);
[[nodiscard]] std::vector<const album*> deleted(const state& s);
// The entry the album shows as its cover: the chosen one while present, else the first.
[[nodiscard]] const entry* cover_of(const album& a);
[[nodiscard]] const album* find(const state& s, std::string_view id);

// ---- the file format ---------------------------------------------------------------------

// {"format":1,"albums":[{id,created,name,cover,deleted,entries:[...]}]} with every stamp. A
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
