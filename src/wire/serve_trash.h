// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// A named folder's trash, for its owner (issue #834, docs/design/28 "A shared folder's trash"):
// the serve_admin verbs trash_list, trash_restore and trash_empty. A delete (op::remove) renames
// a file or folder into `<root>/<kTrashFolder>/<YYYY-MM-DD>/<its sub-path>`; these list what is
// there by day, put a file back where it was, and delete whole days for good.
//
// Only server::state::admin() calls these, and only for a session where admin is open: the
// owner's own, or a computer's unlocked behind the passphrase. Restoring and emptying also need
// the unlock once a passphrase is set. Nothing here logs a path or a name (rule 6).
//
// Every path is reached part by part from the folder with no link at any part (the io *_beneath
// calls), and every sub-path a request names passes safe_relative() and a day YYYY-MM-DD, so a
// request never reaches outside the folder's trash, nor puts a file anywhere outside the folder.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "wire/serve_backup.h"
#include "wire/serve_wire.h"

namespace mv::driftwire::serve::trash {

using answer = std::pair<end_code, std::string>;

// The claim a change takes on a path (serve.cpp's session changes): a restore holds its source
// and its destination the same way, so a move or a delete of either waits.
inline constexpr const char* kChangeClaim = "\x01";

// A list walks at most this many entries of one folder's trash; past it, "capped" says so and the
// totals are of what was walked.
inline constexpr std::size_t kMaxWalk = 100000;
// Entries per page: asked "limit", at most kMaxPage; and never more JSON than kMaxPageBytes, so
// one answer fits a message and the chromes' 256 KB buffers.
inline constexpr std::size_t kDefaultPage = 200;
inline constexpr std::size_t kMaxPage = 1000;
inline constexpr std::size_t kMaxPageBytes = 128 * 1024;

// "2026-12-14": the shape of a trash day's folder name (a real month and day).
[[nodiscard]] bool valid_day(std::string_view day) noexcept;
// Whole days from `day` to `today_unix`'s UTC day (0: today; negative: a day ahead). nullopt: not a day.
[[nodiscard]] std::optional<std::int64_t> days_ago(std::string_view day, std::int64_t today_unix) noexcept;

// trash_list: {"count","bytes","capped","days":[{"day","count","bytes"}],
//              "entries":[{"day","rel","size","mtime"}],"next"?}
// Days newest first; within a day, by sub-path. Every file is counted; only one whose sub-path
// passes safe_relative() is listed (only it can be put back). `offset` pages the entries;
// "next" is the offset of the next page when there is one.
[[nodiscard]] answer list(const root_config& root, std::size_t offset, std::size_t limit);

// trash_restore: the file at `<trash>/<day>/<rel>` back to `<root>/<rel>`, its folders made
// again where they are missing. A taken name gets " (2)", " (3)"…: nothing is ever replaced.
// {"rel": where it went}. Refused "path" for a day or rel that is not one, or a link on the way;
// not_found when it is not in the trash; refused "busy" while another change holds either name.
[[nodiscard]] answer restore(const root_config& root, std::string_view day, std::string_view rel, backup::book* book);

// trash_empty: deletes for good every day folder `older_than_days` or more days old (nullopt: every
// day), as of `now_unix`. {"count": files, "bytes", "days", "left"}: "left" counts days not
// emptied (one being written into, or one that would not go whole). A backup folder's count
// drops by what went.
[[nodiscard]] answer empty(const root_config& root, std::optional<std::int64_t> older_than_days, std::int64_t now_unix,
                           backup::book* book);

// set_trash_days: what the owner may choose (0: off).
[[nodiscard]] constexpr bool valid_auto_days(std::int64_t days) noexcept {
  return days == 0 || days == 30 || days == 90 || days == 365;
}
// How often the service looks whether a new day has come for the automatic emptying.
inline constexpr int kAutoCheckMs = 60 * 60 * 1000;

// The trash's size, for the `roots` report: bytes and files (zero when there is none).
struct usage {
  std::uint64_t bytes = 0;
  std::uint64_t files = 0;
};
[[nodiscard]] usage size_of(const root_config& root);

}  // namespace mv::driftwire::serve::trash
