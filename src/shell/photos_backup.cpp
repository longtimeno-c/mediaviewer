// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/photos_backup.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "core/json.h"
#include "core/trace.h"
#include "io/collision_name.h"
#include "io/file.h"
#include "io/file_port.h"
#include "io/verified_copy.h"

namespace mv::shell::backup {
namespace {

std::int64_t now_unix() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string sanitize(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    c == '-' || c == '_' || c == '.';
    out.push_back(ok ? c : '_');
  }
  return out;
}

// The last `n` components of a path, '/'-joined.
std::string tail_components(std::string_view path, int n) {
  std::size_t end = path.size();
  while (end > 0 && (path[end - 1] == '/' || path[end - 1] == '\\')) --end;
  std::size_t begin = end;
  for (int seen = 0; begin > 0; --begin) {
    const char c = path[begin - 1];
    if ((c == '/' || c == '\\') && ++seen == n) break;
  }
  std::string out(path.substr(begin, end - begin));
  for (char& c : out) {
    if (c == '\\') c = '/';
  }
  return out;
}

bool is_absolute(std::string_view path) {
  if (path.empty()) return false;
  if (path[0] == '/' || path[0] == '\\') return true;
  return path.size() >= 2 && path[1] == ':';  // a drive letter
}

// A manifest row's place under the destination. The manifest keeps a backed-up
// file's place there ("2024/2024-05-17/IMG_0001.HEIC", "2024/IMG_0001.HEIC",
// "IMG_0001.HEIC": as deep as the layout it was written in), not the absolute
// path, so the backup is still found when the share mounts somewhere else
// (/Volumes/photos-1 after a stale /Volumes/photos, a drive letter that moved).
// Rows written before 2026-10-05 held absolute paths, all in the year/day
// layout (the only one then), so their last three components are that place.
std::string stored_place(std::string_view row_path) {
  if (is_absolute(row_path)) return tail_components(row_path, 3);
  std::string out(row_path);
  for (char& c : out) {
    if (c == '\\') c = '/';
  }
  return out;
}

// The files copied so far, keyed by (asset, kind). SQLite, one row per file;
// WAL off and synchronous FULL: it lives on the destination, often a share.
class manifest {
 public:
  ~manifest() { close(); }

  // `read_only`: Check library reads a manifest and changes nothing in the
  // destination, not even this file's schema (no journal on the share, no
  // write lock against another Mac backing up into the same folder). An older
  // manifest then simply has no `found` column or `left_deleted` table.
  [[nodiscard]] expected open(const std::string& path, bool read_only = false) {
    close();
    if (sqlite3_open_v2(path.c_str(), &db_,
                        (read_only ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) |
                            SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
      close();
      return err(status::io);
    }
    // Another writer (a choice being saved, another Mac's backup into this
    // folder) waits its turn instead of failing at once.
    sqlite3_busy_timeout(db_, 10000);
    if (read_only) {
      has_found_ = prepares("SELECT found FROM files LIMIT 0");
      has_left_ = prepares("SELECT hash FROM left_deleted LIMIT 0");
      if (!prepares("SELECT path FROM files LIMIT 0")) {
        close();
        return err(status::io);
      }
      return {};
    }
    const char* ddl =
        "PRAGMA synchronous=FULL;"
        "CREATE TABLE IF NOT EXISTS files("
        "  asset TEXT NOT NULL, kind INTEGER NOT NULL, path TEXT NOT NULL,"
        "  bytes INTEGER NOT NULL, hash TEXT NOT NULL, backed_up INTEGER NOT NULL,"
        "  PRIMARY KEY(asset, kind));"
        "CREATE TABLE IF NOT EXISTS runs("
        "  started INTEGER NOT NULL, finished INTEGER NOT NULL, done INTEGER NOT NULL,"
        "  skipped INTEGER NOT NULL, failed INTEGER NOT NULL, bytes INTEGER NOT NULL);";
    if (sqlite3_exec(db_, ddl, nullptr, nullptr, nullptr) != SQLITE_OK) {
      close();
      return err(status::io);
    }
    // Check library (2026-11-14): a row may say the asset's bytes were found
    // already in the library rather than copied. `path` is then the place under
    // the destination when it is inside it, else the absolute path. An older
    // manifest gains the column, every row 0 (copied); "duplicate column" on a
    // newer one is expected.
    (void)sqlite3_exec(db_, "ALTER TABLE files ADD COLUMN found INTEGER NOT NULL DEFAULT 0", nullptr, nullptr,
                       nullptr);
    // Deleted on purpose (owner, 2026-11-14): bytes someone chose to leave
    // deleted from this destination, by hash, whatever asset they come back as.
    if (sqlite3_exec(db_,
                     "CREATE TABLE IF NOT EXISTS left_deleted(hash TEXT PRIMARY KEY, bytes INTEGER NOT NULL,"
                     " decided INTEGER NOT NULL)",
                     nullptr, nullptr, nullptr) != SQLITE_OK) {
      close();
      return err(status::io);
    }
    has_found_ = true;
    has_left_ = true;
    return {};
  }

  [[nodiscard]] bool prepares(const char* sql) {
    sqlite3_stmt* st = nullptr;
    const bool ok = sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK;
    sqlite3_finalize(st);
    return ok;
  }

  // hash -> bytes of every Leave deleted.
  [[nodiscard]] std::unordered_map<std::string, std::uint64_t> left_deleted() {
    std::unordered_map<std::string, std::uint64_t> out;
    sqlite3_stmt* st = nullptr;
    if (!has_left_ || sqlite3_prepare_v2(db_, "SELECT hash, bytes FROM left_deleted", -1, &st, nullptr) != SQLITE_OK) {
      return out;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char* h = sqlite3_column_text(st, 0);
      if (h) out.emplace(reinterpret_cast<const char*>(h), static_cast<std::uint64_t>(sqlite3_column_int64(st, 1)));
    }
    sqlite3_finalize(st);
    return out;
  }

  [[nodiscard]] bool exec_bound(const char* sql, const std::function<void(sqlite3_stmt*)>& bind) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    bind(st);
    const int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE;
  }
  [[nodiscard]] bool begin() { return sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK; }
  [[nodiscard]] bool commit() { return sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK; }
  void rollback() { (void)sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }

  void close() noexcept {
    if (db_) sqlite3_close(db_);
    db_ = nullptr;
  }

  struct row {
    std::string path;
    std::uint64_t bytes = 0;
    std::string hash;
    bool found = false;
  };

  // The size of every row, found ones included.
  [[nodiscard]] std::vector<std::uint64_t> all_sizes() {
    std::vector<std::uint64_t> out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT DISTINCT bytes FROM files", -1, &st, nullptr) != SQLITE_OK) return out;
    while (sqlite3_step(st) == SQLITE_ROW) out.push_back(static_cast<std::uint64_t>(sqlite3_column_int64(st, 0)));
    sqlite3_finalize(st);
    return out;
  }

  // Every copied row (not the found ones), for Check library's deleted-since list.
  [[nodiscard]] std::vector<row> copied_rows() {
    std::vector<row> out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, has_found_ ? "SELECT path, bytes, hash FROM files WHERE found=0"
                                           : "SELECT path, bytes, hash FROM files",
                           -1, &st, nullptr) != SQLITE_OK) {
      return out;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      row r;
      const unsigned char* p = sqlite3_column_text(st, 0);
      r.path = p ? reinterpret_cast<const char*>(p) : "";
      r.bytes = static_cast<std::uint64_t>(sqlite3_column_int64(st, 1));
      const unsigned char* h = sqlite3_column_text(st, 2);
      r.hash = h ? reinterpret_cast<const char*>(h) : "";
      out.push_back(std::move(r));
    }
    sqlite3_finalize(st);
    return out;
  }

  struct asset_row {
    int kind = 0;
    std::string path;
    bool found = false;
  };
  // Every row of one asset (its original, a Live Photo's video, a RAW).
  [[nodiscard]] std::vector<asset_row> rows_of(const std::string& asset) {
    std::vector<asset_row> out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           has_found_ ? "SELECT kind, path, found FROM files WHERE asset=?"
                                      : "SELECT kind, path, 0 FROM files WHERE asset=?",
                           -1, &st, nullptr) != SQLITE_OK) {
      return out;
    }
    sqlite3_bind_text(st, 1, asset.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
      asset_row r;
      r.kind = sqlite3_column_int(st, 0);
      const unsigned char* p = sqlite3_column_text(st, 1);
      r.path = p ? reinterpret_cast<const char*>(p) : "";
      r.found = sqlite3_column_int(st, 2) != 0;
      out.push_back(std::move(r));
    }
    sqlite3_finalize(st);
    return out;
  }

  // Another asset's row names the same place (the same picture twice in Photos, sent once).
  [[nodiscard]] bool shared(const std::string& path, const std::string& asset) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT 1 FROM files WHERE path=? AND asset<>? LIMIT 1", -1, &st, nullptr) !=
        SQLITE_OK) {
      return true;  // unsure: kept
    }
    sqlite3_bind_text(st, 1, path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, asset.c_str(), -1, SQLITE_TRANSIENT);
    const bool yes = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return yes;
  }

  void forget(const std::string& asset, int kind) {
    (void)exec_bound("DELETE FROM files WHERE asset=? AND kind=?", [&](sqlite3_stmt* st) {
      sqlite3_bind_text(st, 1, asset.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int(st, 2, kind);
    });
  }

  [[nodiscard]] std::optional<row> lookup(const asset_file& f) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           has_found_ ? "SELECT path, bytes, hash, found FROM files WHERE asset=? AND kind=?"
                                      : "SELECT path, bytes, hash, 0 FROM files WHERE asset=? AND kind=?",
                           -1, &st, nullptr) != SQLITE_OK) {
      return std::nullopt;
    }
    sqlite3_bind_text(st, 1, f.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, static_cast<int>(f.kind));
    std::optional<row> out;
    if (sqlite3_step(st) == SQLITE_ROW) {
      row r;
      const unsigned char* p = sqlite3_column_text(st, 0);
      r.path = p ? reinterpret_cast<const char*>(p) : "";
      r.bytes = static_cast<std::uint64_t>(sqlite3_column_int64(st, 1));
      const unsigned char* h = sqlite3_column_text(st, 2);
      r.hash = h ? reinterpret_cast<const char*>(h) : "";
      r.found = sqlite3_column_int(st, 3) != 0;
      out = std::move(r);
    }
    sqlite3_finalize(st);
    return out;
  }

  void record(const asset_file& f, const std::string& path, std::uint64_t bytes, const std::string& hash,
              bool found = false) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "INSERT OR REPLACE INTO files(asset, kind, path, bytes, hash, backed_up, found) "
                           "VALUES(?,?,?,?,?,?,?)",
                           -1, &st, nullptr) != SQLITE_OK) {
      return;
    }
    sqlite3_bind_text(st, 1, f.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, static_cast<int>(f.kind));
    sqlite3_bind_text(st, 3, path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, static_cast<sqlite3_int64>(bytes));
    sqlite3_bind_text(st, 5, hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 6, static_cast<sqlite3_int64>(now_unix()));
    sqlite3_bind_int(st, 7, found ? 1 : 0);
    // A lost row means the next run copies that file again beside itself.
    if (sqlite3_step(st) != SQLITE_DONE) MV_LOG_WARN("photos backup: a manifest row could not be written");
    sqlite3_finalize(st);
  }

  void record_run(const progress& p) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "INSERT INTO runs(started, finished, done, skipped, failed, bytes) VALUES(?,?,?,?,?,?)",
                           -1, &st, nullptr) != SQLITE_OK) {
      return;
    }
    sqlite3_bind_int64(st, 1, p.started_unix);
    sqlite3_bind_int64(st, 2, p.finished_unix);
    sqlite3_bind_int64(st, 3, static_cast<sqlite3_int64>(p.done));
    sqlite3_bind_int64(st, 4, static_cast<sqlite3_int64>(p.skipped));
    sqlite3_bind_int64(st, 5, static_cast<sqlite3_int64>(p.failed));
    sqlite3_bind_int64(st, 6, static_cast<sqlite3_int64>(p.bytes));
    (void)sqlite3_step(st);
    sqlite3_finalize(st);
  }

 private:
  sqlite3* db_ = nullptr;
  bool has_found_ = true;
  bool has_left_ = true;
};

// The user's own report, in the destination: which files did not make it.
void write_report(const std::string& dir, const progress& p, const std::vector<std::string>& failures) {
  const std::string path = io::join_path(dir, "last-run.txt");
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return;
  char when[64] = {};
  const time_t t = static_cast<time_t>(p.finished_unix);
  struct tm tmv {};
#if defined(_WIN32)
  localtime_s(&tmv, &t);
#else
  localtime_r(&t, &tmv);
#endif
  std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tmv);
  std::fprintf(f, "MediaViewer Photos backup, %s\n", when);
  std::fprintf(f, "%s\n", p.state == run_state::done        ? "Finished."
                           : p.state == run_state::cancelled ? "Cancelled; run again to continue."
                                                             : "Stopped on an error; run again to continue.");
  std::fprintf(f,
               "copied and verified: %llu\nalready in the library (not copied): %llu\nalready backed up: %llu\n"
               "failed: %llu\nbytes copied: %llu\n",
               static_cast<unsigned long long>(p.done), static_cast<unsigned long long>(p.found),
               static_cast<unsigned long long>(p.skipped),
               static_cast<unsigned long long>(p.failed), static_cast<unsigned long long>(p.bytes));
  if (p.by_other > 0) {
    std::fprintf(f, "already backed up by %s (not sent again): %llu\n", p.others.empty() ? "another device" : p.others.c_str(),
                 static_cast<unsigned long long>(p.by_other));
  }
  if (p.elsewhere > 0) {
    std::fprintf(f, "being backed up by %s now (counted on the next run): %llu\n",
                 p.others.empty() ? "another device" : p.others.c_str(), static_cast<unsigned long long>(p.elsewhere));
  }
  if (p.unstamped > 0) {
    std::fprintf(f,
                 "copies whose file date could not be set to when the photo was taken (tried again on the next run): "
                 "%llu\n",
                 static_cast<unsigned long long>(p.unstamped));
  }
  if (!failures.empty()) {
    std::fprintf(f, "\nNot backed up (run again, or check the file in Photos):\n");
    for (const std::string& name : failures) std::fprintf(f, "  %s\n", name.c_str());
  }
  std::fclose(f);
}

// Where a fetched original waits for its copy: one name per file, so a file
// fetched ahead and one fetched by the run never share a part file.
// A name the metadata writer may change in place (options::complete decides on the bytes).
bool is_plain_jpeg_name(std::string_view name) {
  const auto dot = name.rfind('.');
  if (dot == std::string_view::npos) return false;
  std::string ext(name.substr(dot + 1));
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext == "jpg" || ext == "jpeg" || ext == "jpe";
}

std::string scratch_file(const std::string& scratch, const asset_file& f) {
  return io::join_path(scratch, sanitize(f.id) + "-" + std::to_string(static_cast<int>(f.kind)) + "-" +
                                    sanitize(f.filename));
}

// The next files' bytes, made ready while the run sends the one before them (options::fetch_ahead).
// Each file is known by its place in the run's order. Workers ask the library for a file on this
// machine first and fetch only when there is none, the lowest place first. Files fetched ahead
// take up to the byte budget in the scratch folder; the place the run is at (the file it will
// wait for) is always fetched, so a file larger than the budget never stalls the run. A place the
// run passed without taking it is dropped (its file removed, its bytes given back). A cancel seen
// by take(), and destroying it, stop every fetch in flight; destroying it removes every fetched
// file nobody took.
class prefetcher {
 public:
  struct ready_file {
    bool ok = false;
    std::string src;  // what to copy from: the library's own file, or `tmp`
    std::string tmp;  // fetched into the scratch folder: the taker removes it ("" when local)
  };

  prefetcher(source& src, std::string scratch, std::size_t workers, std::uint64_t byte_cap)
      : source_(src), scratch_(std::move(scratch)), byte_cap_(byte_cap) {
    workers_.reserve(workers);
    for (std::size_t i = 0; i < workers; ++i) workers_.emplace_back([this] { work(); });
  }
  prefetcher(const prefetcher&) = delete;
  prefetcher& operator=(const prefetcher&) = delete;
  ~prefetcher() {
    {
      std::lock_guard lock(m_);
      stop_.store(true, std::memory_order_release);
    }
    cv_.notify_all();
    for (std::thread& t : workers_) t.join();
    for (auto& [pos, j] : jobs_) {
      if (!j.out.tmp.empty()) (void)io::remove_file(j.out.tmp);
    }
  }

  // Not yet taken, fetched or not.
  [[nodiscard]] std::size_t outstanding() {
    std::lock_guard lock(m_);
    return jobs_.size();
  }
  [[nodiscard]] bool has(std::size_t pos) {
    std::lock_guard lock(m_);
    return jobs_.count(pos) > 0;
  }
  // The run is at `pos`: a place below it was passed without being taken (it
  // had a row after all, or the same file came twice) and is dropped.
  void advance(std::size_t pos) {
    {
      std::lock_guard lock(m_);
      floor_ = pos;
      for (auto it = jobs_.begin(); it != jobs_.end() && it->first < pos;) {
        job& j = it->second;
        if (j.state == job::state_t::running) {
          j.abandoned = true;  // its worker drops it when done
          ++it;
          continue;
        }
        release(j);
        it = jobs_.erase(it);
      }
    }
    cv_.notify_all();
  }
  // `file` outlives this (the run's listing).
  void add(std::size_t pos, const asset_file& file) {
    {
      std::lock_guard lock(m_);
      job& j = jobs_[pos];
      j.file = &file;
    }
    cv_.notify_all();
  }
  // Waits for the file at `pos`; nullopt when `cancel` is set first (the file
  // stays here and goes with this). Its fetched file is the caller's to remove.
  [[nodiscard]] std::optional<ready_file> take(std::size_t pos, const std::atomic<bool>& cancel) {
    std::unique_lock lock(m_);
    floor_ = pos;
    cv_.notify_all();
    for (;;) {
      const auto it = jobs_.find(pos);
      if (it == jobs_.end()) return ready_file{};
      if (it->second.state == job::state_t::ready) {
        ready_file out = std::move(it->second.out);
        if (it->second.counted) scratch_bytes_ -= it->second.file->size;
        jobs_.erase(it);
        lock.unlock();
        cv_.notify_all();  // the budget and the lowest place may have changed
        return out;
      }
      if (cancel.load(std::memory_order_acquire)) {
        // The fetches in flight stop now, not when the run gets round to destroying this.
        stop_.store(true, std::memory_order_release);
        cv_.notify_all();
        return std::nullopt;
      }
      cv_.wait_for(lock, std::chrono::milliseconds(100));
    }
  }

 private:
  struct job {
    enum class state_t : std::uint8_t { queued, running, ready } state = state_t::queued;
    const asset_file* file = nullptr;
    bool counted = false;    // its size is in scratch_bytes_
    bool abandoned = false;  // passed by the run while running: dropped when done
    ready_file out;
  };
  // [m_ held] A job nobody will take: its fetched file goes, its bytes come back.
  void release(job& j) {
    if (!j.out.tmp.empty()) (void)io::remove_file(j.out.tmp);
    j.out.tmp.clear();
    if (j.counted) scratch_bytes_ -= j.file->size;
    j.counted = false;
  }

  void work() {
    std::unique_lock lock(m_);
    for (;;) {
      job* next = nullptr;
      std::size_t pos = 0;
      cv_.wait(lock, [&] {
        if (stop_.load(std::memory_order_acquire)) return true;
        for (auto& [p, j] : jobs_) {
          if (j.state == job::state_t::queued) {
            next = &j;
            pos = p;
            return true;
          }
        }
        return false;
      });
      if (stop_.load(std::memory_order_acquire)) return;
      next->state = job::state_t::running;
      const asset_file& f = *next->file;
      lock.unlock();

      ready_file out;
      if (auto local = stop_.load(std::memory_order_acquire) ? result<std::string>(std::string())
                                                             : source_.local_file(f);
          local && !local->empty()) {
        out.ok = true;
        out.src = std::move(local).value();
        lock.lock();
        finish(pos, std::move(out));
        continue;
      }

      lock.lock();
      job& me = jobs_.at(pos);  // running: never erased under it
      cv_.wait(lock, [&] {
        return stop_.load(std::memory_order_acquire) || me.abandoned || scratch_bytes_ + f.size <= byte_cap_ ||
               pos <= floor_;
      });
      if (stop_.load(std::memory_order_acquire) || me.abandoned) {
        finish(pos, std::move(out));
        continue;
      }
      me.counted = true;
      scratch_bytes_ += f.size;
      lock.unlock();

      const std::string tmp = scratch_file(scratch_, f);
      (void)io::remove_file(tmp);
      if (source_.fetch(f, tmp, &stop_)) {
        out.ok = true;
        out.src = tmp;
        out.tmp = tmp;
      } else {
        (void)io::remove_file(tmp);
      }
      lock.lock();
      finish(pos, std::move(out));
    }
  }
  // [m_ held]
  void finish(std::size_t pos, ready_file out) {
    job& j = jobs_[pos];
    j.out = std::move(out);
    j.state = job::state_t::ready;
    if (j.abandoned) {
      release(j);
      jobs_.erase(pos);
    }
    cv_.notify_all();
  }

  source& source_;
  const std::string scratch_;
  const std::uint64_t byte_cap_;
  std::mutex m_;
  std::condition_variable cv_;
  std::atomic<bool> stop_{false};
  std::map<std::size_t, job> jobs_;
  std::uint64_t scratch_bytes_ = 0;
  std::size_t floor_ = 0;  // the place the run is at: fetched whatever the budget
  std::vector<std::thread> workers_;
};

// How far past the file being copied the run looks for new files to fetch ahead.
constexpr std::size_t kFetchAheadLookahead = 64;
// Files one claims call asks about (a few ahead of the run, so two devices take turns closely).
constexpr std::size_t kClaimsWindow = 8;

}  // namespace

std::string layout_subdir(std::int64_t created_unix, layout folders) {
  if (folders == layout::flat) return {};
  const time_t t = static_cast<time_t>(created_unix);
  struct tm tmv {};
#if defined(_WIN32)
  localtime_s(&tmv, &t);
#else
  localtime_r(&t, &tmv);
#endif
  const char* format = "%Y/%Y-%m-%d";
  switch (folders) {
    case layout::year: format = "%Y"; break;
    case layout::year_month: format = "%Y/%m"; break;
    case layout::year_month_day: format = "%Y/%m/%d"; break;
    case layout::day: format = "%Y-%m-%d"; break;
    case layout::year_day:
    case layout::flat: break;
  }
  char out[32] = {};
  std::strftime(out, sizeof(out), format, &tmv);
  return out;
}

std::string layout_dir(std::string_view destination, std::int64_t created_unix, layout folders) {
  const std::string sub = layout_subdir(created_unix, folders);
  return sub.empty() ? std::string(destination) : io::join_path(destination, io::native_relative(sub));
}

std::string housekeeping_dir(std::string_view destination) {
  return io::join_path(destination, ".mediaviewer-photos-backup");
}

engine::engine() = default;

engine::~engine() {
  cancel();
  join();
}

expected engine::start(std::unique_ptr<source> src, options opts) {
  if (!src || opts.destination.empty() || opts.scratch.empty()) return err(status::invalid_arg);
  if (static_cast<std::uint8_t>(opts.folders) >= kLayoutCount) return err(status::invalid_arg);
  if (running_.load(std::memory_order_acquire)) return err(status::invalid_arg);
  join();
  source_ = std::move(src);
  options_ = std::move(opts);
  if (options_.server) options_.index.reset();
  cancel_.store(false, std::memory_order_release);
  {
    std::lock_guard lock(mutex_);
    progress_ = progress{};
    progress_.state = run_state::listing;
    progress_.started_unix = now_unix();
  }
  running_.store(true, std::memory_order_release);
  thread_ = std::thread([this] { run(); });
  return {};
}

void engine::cancel() noexcept {
  cancel_.store(true, std::memory_order_release);
  // A send in flight (its hash, a connect, the wait for the service) stops too.
  if (running_.load(std::memory_order_acquire) && options_.server) options_.server->stop();
}

void engine::join() noexcept {
  if (thread_.joinable()) thread_.join();
}

bool engine::running() const noexcept { return running_.load(std::memory_order_acquire); }

std::optional<io::content_hash> engine::complete_copy(const std::string& path, const asset_file& file,
                                                      std::uint64_t& bytes, io::content_hash& hash) {
  if (!options_.complete) return std::nullopt;
  const auto done = options_.complete(path, file);
  if (!done || !done->bytes_changed) return std::nullopt;
  const auto st = io::stat_path(path);
  auto h = st ? io::hash_file(path, io::read_mode::sequential, &cancel_) : result<io::content_hash>(err(status::io));
  if (!h) return std::nullopt;
  bytes = st->size;
  hash = *h;
  return hash;
}

progress engine::snapshot() const {
  std::lock_guard lock(mutex_);
  return progress_;
}

check_report engine::last_check() const {
  std::lock_guard lock(mutex_);
  return check_;
}

namespace {

// `path` under `destination` as a manifest place ('/'-separated), or "" when
// it is somewhere else.
std::string place_under(std::string_view destination, std::string_view path) {
  std::string root(destination);
  while (root.size() > 1 && (root.back() == '/' || root.back() == '\\')) root.pop_back();
  if (path.size() <= root.size() + 1 || path.compare(0, root.size(), root) != 0) return {};
  const char sep = path[root.size()];
  if (sep != '/' && sep != '\\') return {};
  std::string out(path.substr(root.size() + 1));
  for (char& c : out) {
    if (c == '\\') c = '/';
  }
  return out;
}

// The library file a found row points at: inside the destination when one is.
const std::string& pick_where(std::string_view destination, const std::vector<std::string>& where) {
  for (const std::string& w : where) {
    if (!place_under(destination, w).empty()) return w;
  }
  return where.front();
}

}  // namespace

void engine::run() {
  const auto set = [this](auto&& fn) {
    std::lock_guard lock(mutex_);
    fn(progress_);
  };
  const auto finish = [&](run_state state, const char* why) {
    set([&](progress& p) {
      p.state = state;
      p.error = why ? why : "";
      p.current.clear();
      p.finished_unix = now_unix();
    });
    running_.store(false, std::memory_order_release);
  };
  const bool check_only = options_.check_only;
  server_folder* const far = options_.server.get();
  // A copy's time, set to when its photo was taken. One that cannot take it (a volume that keeps no
  // such time, a refused change) is counted and said (issue #817); the next run sets it again, as
  // its time still differs.
  const auto stamp = [&](const std::string& path, std::int64_t when) {
    const bool ok = options_.stamp ? options_.stamp(path, when) : static_cast<bool>(io::set_file_times(path, when));
    if (!ok) set([](progress& p) { ++p.unstamped; });
    return ok;
  };
  // The place the files go answers: the folder, or the server's folder.
  const auto destination_answers = [&] {
    if (far) return far->reachable();
    const auto root = io::stat_path(options_.destination);
    return root && root->is_directory;
  };

  auto listed = source_->enumerate(&cancel_);
  if (!listed) {
    finish(cancel_.load() ? run_state::cancelled : run_state::failed,
           listed.error() == status::permission_denied ? "MediaViewer may not read your Photos library."
                                                        : "The Photos library could not be listed.");
    return;
  }
  std::vector<asset_file> files = std::move(listed).value();
  set([&](progress& p) {
    p.total = files.size();
    p.state = check_only ? run_state::checking : run_state::copying;
  });

  const std::string keep = housekeeping_dir(options_.destination);
  const std::string manifest_path = io::join_path(keep, "manifest.sqlite");
  manifest log;
  bool have_log = false;
  if (check_only) {
    // Report only: nothing is created in the destination. An existing manifest
    // is read (and gains the `found` column, its own bookkeeping).
    if (!destination_answers()) {
      {
        std::lock_guard lock(mutex_);
        check_ = check_report{};
        check_.originals = files.size();
      }
      finish(run_state::failed, "The destination folder is not reachable.");
      return;
    }
    if (io::file_exists(manifest_path)) have_log = static_cast<bool>(log.open(manifest_path, true));
  } else {
    if (!io::make_directories(options_.destination) || !io::make_directories(keep) ||
        !io::make_directories(options_.scratch)) {
      finish(run_state::failed, "The destination folder could not be written.");
      return;
    }
    if (far && !far->reachable()) {
      finish(run_state::failed, "The server is not reachable, or this computer may not add files to that folder.");
      return;
    }
    if (!log.open(manifest_path)) {
      finish(run_state::failed, "The backup's manifest could not be opened in the destination.");
      return;
    }
    have_log = true;
  }

  // The library side (docs/plans/check-library.md): walk the destination, hash
  // only the sizes the Photos library has, and learn which manifest files have
  // gone or moved. Without an index (no Import) the backup is as before.
  std::optional<library_check_output> lib;
  std::unordered_map<std::string, std::string> moved;  // manifest place -> where its bytes are now
  std::unordered_set<std::string> gone_places;
  if (options_.index && !cancel_.load(std::memory_order_acquire)) {
    set([&](progress& p) { p.state = run_state::checking; });
    library_check_input in;
    in.destination = options_.destination;
    in.scope = options_.scope;
    {
      std::unordered_set<std::uint64_t> sizes;
      for (const asset_file& f : files) {
        if (f.size > 0) sizes.insert(f.size);
      }
      in.sizes.assign(sizes.begin(), sizes.end());
      std::sort(in.sizes.begin(), in.sizes.end());
    }
    if (have_log) {
      for (manifest::row& r : log.copied_rows()) {
        in.expected.push_back({stored_place(r.path), r.bytes, std::move(r.hash)});
      }
      // The bytes every manifest row relies on are always indexed (a found
      // file moved inside the library is then found where it went, even when
      // PhotoKit gave no size for its asset).
      std::unordered_set<std::uint64_t> sizes(in.sizes.begin(), in.sizes.end());
      for (const std::uint64_t b : log.all_sizes()) {
        if (b > 0 && sizes.insert(b).second) in.sizes.push_back(b);
      }
      std::sort(in.sizes.begin(), in.sizes.end());
    }
    auto checked = options_.index->check(in, &cancel_, [&](const library_progress& lp) {
      set([&](progress& p) {
        p.bytes = lp.bytes_done;
        p.bytes_total = lp.bytes_total;
      });
    });
    if (checked) {
      lib = std::move(checked).value();
      for (const library_gone& g : lib->gone) {
        if (g.moved_to.empty()) {
          gone_places.insert(g.rel);
        } else {
          moved.emplace(g.rel, g.moved_to);
        }
      }
    } else if (checked.error() == status::cancelled || cancel_.load(std::memory_order_acquire)) {
      finish(run_state::cancelled, nullptr);
      return;
    } else {
      MV_LOG_WARN("photos backup: the library index did not answer; backing up without it");
    }
    set([&](progress& p) {
      p.bytes = 0;
      p.bytes_total = 0;
      p.state = check_only ? run_state::checking : run_state::copying;
    });
  }
  const auto size_in_library = [&](std::uint64_t size) {
    return lib && size > 0 && std::binary_search(lib->matched_sizes.begin(), lib->matched_sizes.end(), size);
  };
  // Every library file with these bytes, or nothing (no index, no match, an error).
  // nullopt: the index could not answer (an error is not "nowhere").
  const auto find_answer = [&](std::uint64_t size, const io::content_hash& h)
      -> std::optional<std::vector<std::string>> {
    if (!lib) return std::nullopt;
    auto r = options_.index->find(options_.destination, options_.scope, size, h);
    if (!r) return std::nullopt;
    return std::move(r).value();
  };
  const auto find_in_library = [&](std::uint64_t size, const io::content_hash& h) {
    return find_answer(size, h).value_or(std::vector<std::string>{});
  };
  // A found row's file: inside the destination, its place; else absolute.
  const auto found_path = [&](const std::string& where) {
    std::string place = place_under(options_.destination, where);
    return place.empty() ? where : place;
  };

  check_report report;
  // Deleted on purpose: bytes someone chose to leave deleted, and their sizes
  // (only a size among them costs a hash before a copy).
  const std::unordered_map<std::string, std::uint64_t> left = have_log ? log.left_deleted()
                                                                      : std::unordered_map<std::string, std::uint64_t>{};
  std::unordered_set<std::uint64_t> left_sizes;
  for (const auto& [hash, bytes] : left) left_sizes.insert(bytes);
  // A file backed up and then removed from the folder: held, or left deleted.
  // A backed-up file gone from the folder is copied back, as the phone's backup does (owner,
  // 2026-12-01, reversing 2026-11-14's "held until someone chooses"); only bytes someone chose
  // to Leave deleted in Check library stay out. True: it stays out (the caller goes on).
  const auto hold = [&](const asset_file& f, const manifest::row& row, std::string place) {
    if (left.count(row.hash) == 0) return false;
    if (check_only) {
      report.deleted.push_back({f.id, f.kind, f.filename, std::move(place), row.bytes, true});
    }
    set([&](progress& p) { ++p.left_deleted; });
    return true;
  };

  report.index = lib.has_value();
  report.reachable = true;
  report.originals = files.size();

  std::vector<std::string> failures;
  bool stopped = false;
  const char* abort_why = nullptr;
  // One file did not make it. If the destination itself has gone (the NAS
  // dropped off the network, the drive was unplugged) every file after it
  // would fail too -- each one listed in the report, an iCloud original
  // possibly fetched for nothing -- so the run stops instead; run it again
  // when the folder is back. One stat, only on a failure.
  //
  // A file that fails while the destination still answers is tried once more,
  // after every other file (an iCloud download that timed out, a send the
  // server dropped): by then a passing fault has usually cleared. `order`
  // holds the files' indexes, the first pass's, then each one that failed in
  // it. A retried file leaves the failed count while it is tried again and
  // goes back only if it fails again, so the progress line ends on the files
  // that are still missing; only those are listed in the report.
  std::vector<std::size_t> order(files.size());
  for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
  const std::size_t first_pass = files.size();
  std::size_t k = 0;
  bool failed_again = false;  // the file being retried failed again (counted, listed)
  bool claims_on = far != nullptr && !check_only;  // the server folder says who has what (below)
  std::vector<asset_name> drops;  // claimed by this computer, then failed: another device may take them
  const auto fail_file = [&](const asset_file& f) {
    if (claims_on && !f.cloud.empty()) drops.push_back({f.cloud, f.filename});
    if (k < first_pass) {
      const std::size_t index = order[k];  // a copy: push_back may move the vector
      order.push_back(index);
    } else {
      failures.push_back(f.filename);
      failed_again = true;
    }
    set([&](progress& p) { ++p.failed; });
    if (!destination_answers()) {
      abort_why = far ? "The server is no longer reachable; run again when it is back."
                      : "The destination folder is no longer reachable; run again when it is back.";
      return true;
    }
    return false;
  };
  // Together with a phone (issue #818; docs/design/26 "The Mac and the iPhone at once"): a server
  // folder that keeps who has which photo is asked before a file is fetched, a few files ahead.
  // Done by another device: recorded where it is, never fetched or sent. Busy (another device has
  // it now): put after every other file, and asked about again then. Both list newest first, so
  // each takes the next files nobody has, and the two share the library between them.
  std::unordered_map<std::size_t, server_claim> claimed;  // files index -> the answer
  std::unordered_set<std::size_t> deferred;                // places in `order` added for a busy file
  std::set<std::string> other_names;
  std::uint64_t folder_unstamped = 0;
  const auto ask_claims = [&](std::size_t from) {
    if (!claims_on) return;
    std::vector<asset_name> asks;
    std::vector<std::size_t> which;
    for (std::size_t pos = from; pos < order.size() && asks.size() < kClaimsWindow; ++pos) {
      const std::size_t i = order[pos];
      const asset_file& g = files[i];
      if (g.cloud.empty() || claimed.count(i) > 0) continue;
      // Past the file asked for, only new ones: one with a manifest row is almost always there.
      if (pos != from && log.lookup(g)) continue;
      asks.push_back({g.cloud, g.filename});
      which.push_back(i);
    }
    if (asks.empty()) return;
    if (drops.size() > kClaimsAtOnce) drops.resize(kClaimsAtOnce);
    auto r = far->claims(asks, drops);
    if (!r) {
      // An older service, or a folder that is not a backup folder: alone, as before. Any other
      // error: these files go on as this computer's (the send itself finds an identical copy).
      if (r.error() == status::unsupported_format) claims_on = false;
      for (const std::size_t i : which) claimed[i] = server_claim{};
      return;
    }
    drops.clear();
    folder_unstamped = r->unstamped;
    for (std::size_t j = 0; j < which.size(); ++j) claimed[which[j]] = std::move(r->answers[j]);
  };
  // Asked once at the start with nothing to ask: whether the server folder keeps who has what at
  // all, and so that it dates any copy it could not before (issue #817) on a run with nothing new.
  if (claims_on) {
    if (auto r = far->claims({}, {})) {
      folder_unstamped = r->unstamped;
    } else if (r.error() == status::unsupported_format) {
      claims_on = false;
    }
  }
  // iCloud's id for each file not backed up yet (a file with a row needs no asking), from Photos
  // in batches; a source that knows them already has filled them in.
  if (claims_on) {
    constexpr std::size_t kCloudBatch = 500;
    std::vector<std::string> ids;
    std::unordered_map<std::string, std::vector<std::size_t>> files_of;
    for (std::size_t i = 0; i < files.size(); ++i) {
      if (!files[i].cloud.empty() || (have_log && log.lookup(files[i]))) continue;
      auto [at, fresh] = files_of.try_emplace(files[i].id);
      at->second.push_back(i);
      if (fresh) ids.push_back(files[i].id);
    }
    for (std::size_t from = 0; from < ids.size() && !cancel_.load(std::memory_order_acquire); from += kCloudBatch) {
      const std::vector<std::string> batch(ids.begin() + static_cast<std::ptrdiff_t>(from),
                                           ids.begin() + static_cast<std::ptrdiff_t>(std::min(ids.size(), from + kCloudBatch)));
      const auto cloud = source_->cloud_ids(batch);
      if (cloud.size() != batch.size()) break;  // none known
      for (std::size_t j = 0; j < batch.size(); ++j) {
        if (cloud[j].empty() || cloud[j].size() > 128) continue;
        for (const std::size_t i : files_of[batch[j]]) files[i].cloud = cloud[j];
      }
    }
  }

  // Fetched ahead (options::fetch_ahead): a new file (no manifest row, so the loop below will need
  // its bytes) a little past this one is handed to the prefetcher. A file with a row is fetched
  // here as before, if at all: most are already backed up and need nothing. So is the retry pass:
  // a file that failed is fetched again only after every other file, as before.
  std::unique_ptr<prefetcher> ahead;
  if (!check_only && have_log && options_.fetch_ahead > 0) {
    ahead = std::make_unique<prefetcher>(*source_, options_.scratch, options_.fetch_ahead, options_.fetch_ahead_bytes);
  }
  std::size_t scanned = 0;  // places in `order` already considered for fetching ahead
  const auto plan_ahead = [&] {
    if (!ahead) return;
    ahead->advance(k);
    if (scanned < k) scanned = k;  // this file too: the run waits for it below
    while (scanned < first_pass && scanned <= k + kFetchAheadLookahead &&
           ahead->outstanding() < options_.fetch_ahead) {
      const asset_file& next = files[order[scanned]];
      if (!log.lookup(next)) {
        // Never fetched ahead when another device has it or had it.
        if (claims_on && !next.cloud.empty() && claimed.count(order[scanned]) == 0) ask_claims(scanned);
        const auto c = claimed.find(order[scanned]);
        if (c == claimed.end() || c->second.k == server_claim::kind::mine) ahead->add(scanned, next);
      }
      ++scanned;
    }
  };
  for (; k < order.size(); ++k) {
    const asset_file& f = files[order[k]];
    const bool second_look = deferred.count(k) > 0;  // a busy file, back after every other
    if (k >= first_pass && !second_look) {
      failed_again = false;
      set([&](progress& p) {
        p.retrying = order.size() - first_pass - deferred.size();
        --p.failed;
      });
    }
    if (cancel_.load(std::memory_order_acquire)) {
      stopped = true;
      break;
    }
    plan_ahead();
    if (k >= first_pass && !second_look) set([&](progress& p) { ++p.retried; });
    set([&](progress& p) { p.current = f.filename; });

    // Already there: the manifest says so and the file is where it was.
    if (const auto row = have_log ? log.lookup(f) : std::nullopt) {
      if (row->found) {
        // Found in the library before: still there by content, wherever it
        // has been moved to since; without an index, at the place recorded.
        // An empty place: an asset whose bytes someone chose to leave deleted
        // (recorded so it is not fetched again each run; see below).
        if (row->path.empty()) {
          // Left deleted once: it stays out while that choice stands; else copied below.
          if (hold(f, *row, row->path)) continue;
        } else {
          // Gone only when that is certain: nothing is at the place (not found,
          // not merely a stat that failed), its folder answers (2026-11-09: an
          // offline share is not a deletion), and the index, in a scope that can
          // see the place, answered "nowhere". An error, a scope that cannot see
          // it (found under "every library", checked now under "this folder"),
          // or an unreachable folder all leave it found.
          if (far) {  // no index there: nothing is ever recorded as found with a place
            ++report.in_backup;
            set([&](progress& p) { ++p.skipped; });
            continue;
          }
          const bool outside = is_absolute(row->path);
          const std::string where = outside ? row->path
                                            : io::join_path(options_.destination, io::native_relative(row->path));
          const auto st = io::stat_path(where);
          io::content_hash h;
          const bool index_sees = lib && io::content_hash::from_hex(row->hash, h) &&
                                  (!outside || options_.scope == library_scope::library);
          enum class verdict { still, gone, recopy } v = verdict::still;
          if (st && !st->is_directory && st->size == row->bytes) {
            v = verdict::still;
          } else if (st && !st->is_directory) {
            // Something else at its place now (edited, replaced): copied again,
            // as a copied file is, unless its bytes are elsewhere in the library.
            const auto answer = index_sees ? find_answer(row->bytes, h) : std::nullopt;
            v = answer && !answer->empty() ? verdict::still : answer || !index_sees ? verdict::recopy : verdict::still;
          } else if (!st && st.error() == status::not_found) {
            const std::string parent(io::parent_of(where));
            const auto folder = io::stat_path(parent);
            bool folder_answers = folder && folder->is_directory;
            // Outside the backup, an empty folder is not proof: an offline
            // share's mount point is often left behind empty. Its folder must
            // hold something else for this file to count as removed.
            if (folder_answers && outside) {
              const auto children = io::list_children(parent, true);
              folder_answers = children && !children->empty();
            }
            if (!folder_answers) {
              v = verdict::still;
            } else if (index_sees) {
              const auto answer = find_answer(row->bytes, h);
              v = answer && answer->empty() ? verdict::gone : verdict::still;
            } else {
              v = verdict::gone;
            }
          }
          if (v == verdict::still) {
            ++report.in_backup;
            set([&](progress& p) { ++p.skipped; });
            continue;
          }
          // Its bytes were in the library and someone removed them: copied back, as a
          // copied file is (below), unless someone chose to leave them deleted.
          if (v == verdict::gone && hold(f, *row, row->path)) continue;
        }
      } else {
        // Wherever it was written, in whichever layout: a layout change moves nothing.
        const std::string place = stored_place(row->path);
        if (far) {
          // On the server: there, or the server could not say (never taken for deleted),
          // or gone from it: sent again, as a file deleted from a folder is copied back.
          const auto there = far->has(place);
          // "Not there" or no answer is believed only from a folder that answers now: a
          // server gone, or its drive unplugged (which also reads as not found), stops the
          // run here rather than holding, or waiting on, every file after this one.
          if ((!there || !there.value()) && !destination_answers()) {
            abort_why = "The server is no longer reachable; run again when it is back.";
            break;
          }
          if (!(there && !there.value())) {
            ++report.in_backup;
            set([&](progress& p) { ++p.skipped; });
            continue;
          }
          // Gone from the server: sent again (below), unless left deleted.
          if (hold(f, *row, place)) continue;
        } else {
          const std::string where = io::join_path(options_.destination, io::native_relative(place));
          const auto st = io::stat_path(where);
          if (st && !st->is_directory && st->size == row->bytes) {
            // Copies made before 2026-12-01 carry the time they were copied, so
            // a 2022 photo read as 2026 wherever the file's time is the date.
            // Each takes its photo's time once, on the next run that sees it,
            // and with it the place and date the library knows and it lacks.
            if (!check_only && f.created_unix > 0 && st->mtime_unix != f.created_unix) {
              std::uint64_t bytes = st->size;
              io::content_hash h;
              const bool known = io::content_hash::from_hex(row->hash, h);
              if (const auto now = complete_copy(where, f, bytes, h)) {
                log.record(f, row->path, bytes, now->hex());
              }
              if (stamp(where, f.created_unix) && lib && known) {
                options_.index->record(options_.destination, where, bytes, f.created_unix, h);
              }
            }
            ++report.in_backup;
            set([&](progress& p) { ++p.skipped; });
            continue;
          }
          // Something else is at its place now (edited in place, replaced):
          // copied again beside it, as before (a new name, never an overwrite).
          // Absent means not found: a stat that failed otherwise says nothing.
          const bool absent = !st && st.error() == status::not_found;
          if (!st && !absent) {
            ++report.in_backup;
            set([&](progress& p) { ++p.skipped; });
            continue;
          }
          // Not where it was put, but its bytes are elsewhere in the library:
          // moved (reorganised by someone), not deleted. Found, not copied again.
          if (const auto it = moved.find(place); it != moved.end()) {
            if (check_only) {
              report.in_library.push_back({f.filename, {it->second}});
            } else {
              log.record(f, found_path(it->second), row->bytes, row->hash, true);
              set([&](progress& p) { ++p.found; });
            }
            continue;
          }
          // Deleted since it was backed up: copied back (below), as the phone's backup does
          // (owner, 2026-12-01), unless someone chose Leave deleted. The destination answers and
          // holds this manifest, so this is the real folder, not an offline share's empty mount.
          if (absent && hold(f, *row, place)) continue;
        }
      }
    }

    if (check_only) {
      // Report only: never fetch from iCloud to answer a question.
      if (!size_in_library(f.size)) {
        ++report.to_copy;
        report.to_copy_bytes += f.size;
        continue;
      }
      auto local = source_->local_file(f);
      if (!local || local->empty()) {
        ++report.unconfirmed;
        continue;
      }
      const auto st = io::stat_path(*local);
      auto h = st ? io::hash_file(*local, io::read_mode::sequential, &cancel_) : result<io::content_hash>(err(status::io));
      if (!h) {
        if (cancel_.load(std::memory_order_acquire)) {
          stopped = true;
          break;
        }
        ++report.to_copy;
        report.to_copy_bytes += f.size;
        continue;
      }
      std::vector<std::string> where = find_in_library(st->size, *h);
      if (where.empty()) {
        ++report.to_copy;
        report.to_copy_bytes += f.size;
      } else {
        report.in_library.push_back({f.filename, std::move(where)});
      }
      continue;
    }

    // Another device delivered it, or has it now (ask_claims above).
    if (claims_on && !f.cloud.empty()) {
      const std::size_t index = order[k];
      // Asked afresh on a second look, and before a failed file is tried again (its claim was
      // given up when it failed): it may be done now, or another device's.
      if (second_look || k >= first_pass) claimed.erase(index);
      if (claimed.count(index) == 0) ask_claims(k);
      if (const auto c = claimed.find(index); c != claimed.end()) {
        const server_claim& a = c->second;
        if (a.k == server_claim::kind::done) {
          log.record(f, a.place, a.size, a.hash);
          set([&](progress& p) {
            if (a.other) {
              ++p.by_other;
            } else {
              ++p.skipped;
            }
          });
          if (a.other && !a.by.empty()) other_names.insert(a.by);
          ++report.in_backup;
          continue;
        }
        if (a.k == server_claim::kind::busy) {
          if (!a.by.empty()) other_names.insert(a.by);
          if (!second_look) {
            deferred.insert(order.size());
            order.push_back(index);
          } else {
            set([&](progress& p) { ++p.elsewhere; });
          }
          continue;
        }
      }
    }

    std::string src;
    std::string tmp;
    if (ahead && ahead->has(k)) {
      auto got = ahead->take(k, cancel_);
      if (!got) {
        stopped = true;
        break;
      }
      if (!got->ok) {
        if (cancel_.load(std::memory_order_acquire)) {
          stopped = true;
          break;
        }
        if (fail_file(f)) break;
        continue;
      }
      src = std::move(got->src);
      tmp = std::move(got->tmp);
    } else if (auto local = source_->local_file(f); local && !local->empty()) {
      src = std::move(local).value();
    } else {
      tmp = scratch_file(options_.scratch, f);
      (void)io::remove_file(tmp);
      if (auto fetched = source_->fetch(f, tmp, &cancel_); !fetched) {
        (void)io::remove_file(tmp);
        if (cancel_.load(std::memory_order_acquire)) {
          stopped = true;
          break;
        }
        if (fail_file(f)) break;
        continue;
      }
      src = tmp;
    }

    // Already in the library by content (however it got there): recorded as
    // found, not copied. Bytes someone chose to leave deleted are not copied
    // either, whatever asset they came back as. Only a size the library (or
    // the left-deleted list) has costs this extra read.
    if (lib || !left_sizes.empty()) {
      if (const auto st = io::stat_path(src);
          st && (size_in_library(st->size) || left_sizes.count(st->size) > 0)) {
        if (auto h = io::hash_file(src, io::read_mode::sequential, &cancel_)) {
          if (left.count(h->hex()) > 0) {
            if (!tmp.empty()) (void)io::remove_file(tmp);
            // Remembered for this asset too (an empty place), so later runs
            // hold it without fetching it again; Copy again forgets the row.
            log.record(f, std::string(), st->size, h->hex(), true);
            set([&](progress& p) { ++p.left_deleted; });
            continue;
          }
          std::vector<std::string> where = find_in_library(st->size, *h);
          if (!where.empty()) {
            if (!tmp.empty()) (void)io::remove_file(tmp);
            log.record(f, found_path(pick_where(options_.destination, where)), st->size, h->hex(), true);
            set([&](progress& p) { ++p.found; });
            continue;
          }
        } else if (cancel_.load(std::memory_order_acquire)) {
          if (!tmp.empty()) (void)io::remove_file(tmp);
          stopped = true;
          break;
        }
      }
    }

    const std::string sub = layout_subdir(f.created_unix, options_.folders);
    if (far) {
      const bool fetched = !tmp.empty();
      // A plain JPEG without the date or place Photos knows gets them in its own tags before it
      // is sent (issue #817; owner 2026-12-14: Photos' date, as Photos shows it), as a copy into a
      // folder does after it lands. Only ever a copy of ours: a file Photos keeps on this Mac is
      // copied to the scratch folder first, and the library is never written. Not completed (a
      // HEIC, a clip, a JPEG with its own date, a writer that refused): sent as it is.
      if (options_.complete && is_plain_jpeg_name(f.filename)) {
        std::string work = tmp;
        if (work.empty()) {
          work = scratch_file(options_.scratch, f);
          (void)io::remove_file(work);
          io::copy_options once;
          const std::string targets[] = {work};
          if (!io::verified_copy(src, targets, once)) {
            (void)io::remove_file(work);
            work.clear();
          }
        }
        if (!work.empty()) {
          std::uint64_t bytes = 0;
          io::content_hash ignored;
          (void)complete_copy(work, f, bytes, ignored);  // hashed below, as it is now
          src = work;
          tmp = work;
        }
      }
      // To the server: hashed here for the manifest (the service checks the bytes it got
      // against the same hash before the file takes its name), then sent.
      const auto st = io::stat_path(src);
      auto h = st ? io::hash_file(src, io::read_mode::sequential, &cancel_) : result<io::content_hash>(err(status::io));
      put_about about;
      about.taken = f.created_unix;
      about.cloud = f.cloud;
      auto name = h ? far->put(src, sub, f.filename, about, &cancel_,
                               [&](std::uint64_t delta) { set([&](progress& p) { p.bytes += delta; }); })
                    : result<put_done>(err(h.error()));
      if (!tmp.empty()) (void)io::remove_file(tmp);
      if (!name) {
        if (cancel_.load(std::memory_order_acquire)) {
          stopped = true;
          break;
        }
        if (fail_file(f)) break;
        continue;
      }
      log.record(f, sub.empty() ? name->name : sub + "/" + name->name, st->size, h->hex());
      set([&](progress& p) {
        ++p.done;
        if (fetched) ++p.fetched;
        if (!name->stamped) ++p.unstamped;
      });
      continue;
    }
    const std::string dir = sub.empty() ? options_.destination
                                        : io::join_path(options_.destination, io::native_relative(sub));
    // The folder is made only now, after the bytes are here (a fetch can take
    // minutes): a destination that went away meanwhile is never made again on
    // this Mac's disk (a stale /Volumes mount point), the run stops instead.
    const auto root = io::stat_path(options_.destination);
    if (!root || !root->is_directory || !io::make_directories(dir)) {
      if (!tmp.empty()) (void)io::remove_file(tmp);
      if (fail_file(f)) break;
      continue;
    }
    // Never overwrite: another asset's file of the same name in the same
    // folder gets "(2)" (io/collision_name.h, the F7/F8 rule).
    const std::string name = io::unique_name(
        f.filename, [&](std::string_view candidate) { return io::file_exists(io::join_path(dir, candidate)); });
    if (name.empty()) {
      if (!tmp.empty()) (void)io::remove_file(tmp);
      if (fail_file(f)) break;
      continue;
    }
    const std::string final_path = io::join_path(dir, name);

    io::copy_options copy;
    copy.cancel = &cancel_;
    copy.on_progress = [&](std::uint64_t delta) {
      set([&](progress& p) { p.bytes += delta; });
    };
    const std::string targets[] = {final_path};
    auto copied = io::verified_copy(src, targets, copy);
    if (!tmp.empty()) (void)io::remove_file(tmp);
    if (!copied) {
      if (copied.error() == status::cancelled || cancel_.load(std::memory_order_acquire)) {
        stopped = true;
        break;
      }
      if (fail_file(f)) break;
      continue;
    }
    const io::copy_target_result& t = copied->targets[0];
    if (!io::copy_succeeded(t.outcome)) {
      if (t.outcome == io::copy_target_outcome::cancelled) {
        stopped = true;
        break;
      }
      if (fail_file(f)) break;
      continue;
    }
    // What the library knows and the copy lacks (its place, its date taken)
    // goes into it; then the copy carries the time its photo was taken, not
    // the time it was copied: search, Finder and the phone date a file
    // without a date of its own by it.
    std::uint64_t bytes = copied->bytes;
    io::content_hash hash = copied->source_hash;
    (void)complete_copy(final_path, f, bytes, hash);
    if (f.created_unix > 0) (void)stamp(final_path, f.created_unix);
    log.record(f, sub.empty() ? name : sub + "/" + name, bytes, hash.hex());
    // The library index learns the copy, so Import (and the next check)
    // knows these bytes are here without reading them.
    if (lib) {
      if (const auto st = io::stat_path(final_path)) {
        options_.index->record(options_.destination, final_path, st->size, st->mtime_unix, hash);
      }
    }
    set([&](progress& p) {
      ++p.done;
      if (!tmp.empty()) ++p.fetched;
    });
  }

  // Every fetch ahead stops; a file fetched for a place the loop never reached is removed.
  ahead.reset();

  // Photos deleted from Photos since the last run: their copies to the destination's trash, as
  // the phone's backup does (owner, 2026-12-01; src/mobile/backup.cpp trash_deleted). Only after
  // a whole run, so the listing it checks against is complete.
  if (!check_only && !stopped && !abort_why && k >= order.size()) {
    if (const std::vector<std::string> deleted = source_->deleted(); !deleted.empty()) {
      std::unordered_set<std::string> in_photos;
      for (const asset_file& f : files) in_photos.insert(f.id);
      // Backed up here, and not in Photos again (restored from Recently Deleted: its copy stays).
      // A found row is the person's own file elsewhere in the library, never ours to move.
      std::vector<std::string> going;
      for (const std::string& id : deleted) {
        if (in_photos.count(id) > 0) continue;
        const auto rows = log.rows_of(id);
        if (std::any_of(rows.begin(), rows.end(), [](const auto& r) { return !r.found && !r.path.empty(); })) {
          going.push_back(id);
        }
      }
      // #832 S4: what Clear out deleted on purpose (its journal) goes however many; only the
      // rest can look like a library reset.
      const std::vector<std::string> journal = source_->deliberate();
      const std::unordered_set<std::string> deliberate(journal.begin(), journal.end());
      const bool bulk = static_cast<std::size_t>(std::count_if(going.begin(), going.end(), [&](const std::string& id) {
                          return deliberate.count(id) == 0;
                        })) > kMaxDeletedAtOnce;
      const std::unordered_set<std::string> to_go(going.begin(), going.end());
      char day[16] = {};
      const std::time_t now = std::time(nullptr);
      std::tm tmv{};
#if defined(_WIN32)
      localtime_s(&tmv, &now);
#else
      localtime_r(&now, &tmv);
#endif
      std::strftime(day, sizeof(day), "%Y-%m-%d", &tmv);
      std::vector<std::string> handled;
      for (const std::string& id : deleted) {
        if (cancel_.load(std::memory_order_acquire)) break;
        bool finished = true;
        if (to_go.count(id) > 0 && (!bulk || deliberate.count(id) > 0)) {
          for (const auto& r : log.rows_of(id)) {
            if (r.found || r.path.empty()) continue;
            const std::string place = stored_place(r.path);
            if (!log.shared(r.path, id)) {
              bool in_trash = false;
              if (far) {
                in_trash = static_cast<bool>(far->trash(place));
              } else {
                const std::string from = io::join_path(options_.destination, io::native_relative(place));
                const std::string to_dir = io::join_path(
                    options_.destination,
                    io::native_relative(std::string(kTrashFolder) + "/" + day + "/" + std::string(io::parent_of(place))));
                const auto st = io::stat_path(from);
                if (!st && st.error() == status::not_found) {
                  in_trash = true;  // gone already
                } else if (st && io::make_directories(to_dir)) {
                  const std::string name = io::unique_name(std::string(io::file_name_of(place)), [&](std::string_view c) {
                    return io::file_exists(io::join_path(to_dir, c));
                  });
                  const auto r2 = name.empty() ? result<io::rename_outcome>(err(status::io))
                                               : io::rename_no_replace(from, io::join_path(to_dir, name));
                  in_trash = r2 && r2.value() == io::rename_outcome::renamed;
                }
              }
              if (!in_trash) {
                finished = false;
                break;
              }
              set([&](progress& p) { ++p.trashed; });
            }
            log.forget(id, r.kind);
          }
        }
        if (finished) handled.push_back(id);
      }
      source_->deleted_handled(handled);
    }
  }

  // Stopped (paused, or the destination went) with files still to retry: they
  // are failures of this run, counted and listed. One mid-retry, not failed
  // again, left the count when its retry began.
  if (k < order.size()) {
    std::size_t j = k < first_pass ? first_pass : k;
    if (k >= first_pass) {
      if (failed_again) {
        ++j;
      } else if (deferred.count(k) == 0) {
        set([&](progress& p) { ++p.failed; });
      }
    }
    // A file another device had was not this run's to fail.
    for (; j < order.size(); ++j) {
      if (deferred.count(j) == 0) failures.push_back(files[order[j]].filename);
    }
  }
  // At the end, with the files claimed and then failed given up: how many copies the folder has
  // left undated now.
  if (claims_on && abort_why == nullptr && !cancel_.load(std::memory_order_acquire)) {
    if (drops.size() > kClaimsAtOnce) drops.resize(kClaimsAtOnce);
    if (auto r = far->claims({}, drops)) folder_unstamped = r->unstamped;
  }
  if (!other_names.empty() || folder_unstamped > 0) {
    std::string names;
    for (const std::string& n : other_names) names += (names.empty() ? "" : ", ") + n;
    set([&](progress& p) {
      p.others = std::move(names);
      // The server's count is the folder's: copies either device sent, still not dated.
      p.unstamped = std::max(p.unstamped, folder_unstamped);
    });
  }

  if (check_only) {
    if (lib) {
      report.gone = lib->gone;
      report.duplicates = lib->duplicates;
      report.library_files = lib->library_files;
      report.hashed = lib->hashed;
      report.remembered = lib->remembered;
    }
    {
      std::lock_guard lock(mutex_);
      check_ = std::move(report);
    }
    finish(stopped ? run_state::cancelled : run_state::done, nullptr);
    MV_LOG_INFO("photos check: %s", stopped ? "cancelled" : "done");
    return;
  }

  (void)io::remove_tree(options_.scratch);
  finish(abort_why ? run_state::failed : stopped ? run_state::cancelled : run_state::done, abort_why);
  const progress final_state = snapshot();
  log.record_run(final_state);
  write_report(keep, final_state, failures);
  MV_LOG_INFO("photos backup: %s, %llu copied, %llu found in the library, %llu already there, %llu failed",
              abort_why ? "destination gone" : stopped ? "cancelled" : "done", static_cast<unsigned long long>(final_state.done),
              static_cast<unsigned long long>(final_state.found),
              static_cast<unsigned long long>(final_state.skipped),
              static_cast<unsigned long long>(final_state.failed));
}

expected decide_deleted(std::string_view destination, const std::vector<deleted_choice>& choices) {
  const std::string path = io::join_path(housekeeping_dir(destination), "manifest.sqlite");
  if (!io::file_exists(path)) return err(status::not_found);
  manifest log;
  MV_TRY_VOID(log.open(path));
  if (!log.begin()) return err(status::io);
  bool ok = true;
  for (const deleted_choice& c : choices) {
    asset_file f;
    f.id = c.asset;
    f.kind = c.kind;
    const auto row = log.lookup(f);
    if (!row) {
      log.rollback();
      return err(status::invalid_arg);
    }
    if (c.copy_again) {
      // Forget the row: the next run sees a new file (and still skips it if its
      // bytes are in the library). Forget a Leave deleted for those bytes too.
      ok = log.exec_bound("DELETE FROM files WHERE asset=? AND kind=?", [&](sqlite3_stmt* st) {
             sqlite3_bind_text(st, 1, c.asset.c_str(), -1, SQLITE_TRANSIENT);
             sqlite3_bind_int(st, 2, static_cast<int>(c.kind));
           }) &&
           log.exec_bound("DELETE FROM left_deleted WHERE hash=?", [&](sqlite3_stmt* st) {
             sqlite3_bind_text(st, 1, row->hash.c_str(), -1, SQLITE_TRANSIENT);
           }) &&
           // Other assets held only because these bytes were left deleted (an
           // empty place) are forgotten too: they are copied again with them.
           log.exec_bound("DELETE FROM files WHERE hash=? AND found=1 AND path=''", [&](sqlite3_stmt* st) {
             sqlite3_bind_text(st, 1, row->hash.c_str(), -1, SQLITE_TRANSIENT);
           });
    } else {
      ok = row->hash.size() == 64 &&
           log.exec_bound("INSERT OR REPLACE INTO left_deleted(hash, bytes, decided) VALUES(?,?,?)",
                          [&](sqlite3_stmt* st) {
                            sqlite3_bind_text(st, 1, row->hash.c_str(), -1, SQLITE_TRANSIENT);
                            sqlite3_bind_int64(st, 2, static_cast<sqlite3_int64>(row->bytes));
                            sqlite3_bind_int64(st, 3, static_cast<sqlite3_int64>(now_unix()));
                          });
    }
    if (!ok) break;
  }
  if (!ok || !log.commit()) {
    log.rollback();
    return err(status::io);
  }
  return {};
}

std::string check_report_json(const check_report& r) {
  json::writer w;
  w.begin_object();
  w.key("index").boolean(r.index);
  w.key("reachable").boolean(r.reachable);
  w.key("originals").integer(static_cast<std::int64_t>(r.originals));
  w.key("in_backup").integer(static_cast<std::int64_t>(r.in_backup));
  w.key("in_library_count").integer(static_cast<std::int64_t>(r.in_library.size()));
  w.key("to_copy").integer(static_cast<std::int64_t>(r.to_copy));
  w.key("to_copy_bytes").integer(static_cast<std::int64_t>(r.to_copy_bytes));
  w.key("unconfirmed").integer(static_cast<std::int64_t>(r.unconfirmed));
  w.key("library_files").integer(static_cast<std::int64_t>(r.library_files));
  w.key("hashed").integer(r.hashed);
  w.key("remembered").integer(r.remembered);
  w.key("in_library").begin_array();
  for (const check_report::found_file& f : r.in_library) {
    w.begin_object();
    w.key("name").string(f.name);
    w.key("where").begin_array();
    for (const std::string& p : f.where) w.string(p);
    w.end_array();
    w.end_object();
  }
  w.end_array();
  w.key("gone").begin_array();
  for (const library_gone& g : r.gone) {
    w.begin_object();
    w.key("rel").string(g.rel);
    w.key("moved_to").string(g.moved_to);
    w.end_object();
  }
  w.end_array();
  w.key("deleted").begin_array();
  for (const check_report::deleted_file& d : r.deleted) {
    w.begin_object();
    w.key("asset").string(d.asset);
    w.key("kind").integer(static_cast<int>(d.kind));
    w.key("name").string(d.name);
    w.key("place").string(d.place);
    w.key("bytes").integer(static_cast<std::int64_t>(d.bytes));
    w.key("left").boolean(d.left);
    w.end_object();
  }
  w.end_array();
  w.key("duplicates").begin_array();
  for (const library_group& g : r.duplicates) {
    w.begin_object();
    w.key("size").integer(static_cast<std::int64_t>(g.size));
    w.key("paths").begin_array();
    for (const std::string& p : g.paths) w.string(p);
    w.end_array();
    w.end_object();
  }
  w.end_array();
  w.end_object();
  return w.take();
}

}  // namespace mv::shell::backup
