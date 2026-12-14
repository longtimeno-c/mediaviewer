// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Mac's Photos backup and the iPhone's backup into one server folder at the same time
// (owner, 2026-12-14: "when my phone and mac are backing up at the same time they should also
// work together as i think one spends half its time overwriting the other"). Two paired devices
// against a real `driftwire serve` on loopback, one iCloud library: the phone's engine
// (src/mobile/backup.h) over its link, the Mac's (src/shell/photos_backup.h) over a server folder
// on its own link, exactly the ops remote::library sends. Each fetch from "iCloud" takes a
// moment, as it does, so the two runs overlap for real.
// Filter with "[backup-together]"; nothing here leaves 127.0.0.1.
#include <sodium.h>

#include "catch_compat.h"

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#include "io/content_hash.h"
#include "io/file_port.h"
#include "mobile/backup.h"
#include "mobile/link.h"
#include "shell/photos_backup.h"
#include "wire/known.h"
#include "wire/secrets.h"
#include "wire/net.h"
#include "wire/serve.h"
#include "wire/serve_backup.h"

namespace fs = std::filesystem;
namespace mob = mv::mobile;
namespace pb = mv::mobile::backup;   // the phone's
namespace mb = mv::shell::backup;    // the Mac's
namespace serve = mv::driftwire::serve;
namespace dw = mv::driftwire;

namespace {

using key32 = std::array<std::uint8_t, 32>;

key32 random_key() {
  key32 k;
  randombytes_buf(k.data(), k.size());
  return k;
}

void write_file(const fs::path& p, std::string_view text) {
  fs::create_directories(p.parent_path());
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string read_all(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

struct temp_root {
  fs::path root;
  temp_root() {
    root = fs::temp_directory_path() / ("mv_together_" + std::to_string(randombytes_random()));
    fs::create_directories(root);
  }
  ~temp_root() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
};

const std::string kBackupRoot = "b0b0b0b0b0b0b0b0";
const std::string kLibrary = "library-1";

// One iCloud library, as both devices see it: each photo's cloud id, its files' names and bytes,
// when it was taken. Newest first, as both list it.
struct library {
  struct photo {
    std::string cloud;
    std::string local_mac, local_phone;  // a local id is per device
    std::int64_t taken = 0;
    std::vector<std::pair<std::string, std::string>> files;  // name, bytes (first: the photo)
  };
  std::vector<photo> photos;
  std::uint64_t bytes = 0;
  std::size_t file_count = 0;

  library(int count, std::uint32_t seed) {
    std::mt19937 rng(seed);
    for (int i = 0; i < count; ++i) {
      photo p;
      p.cloud = "CLOUD-" + std::to_string(1000 + i);
      p.local_mac = "MAC-" + std::to_string(i) + "/L0/001";
      p.local_phone = "PHONE-" + std::to_string(i) + "/L0/001";
      // Noon UTC on its own day, newest first: the same day in every time zone a test runs in.
      p.taken = 1735732800 - static_cast<std::int64_t>(i) * 86400 * 3;
      const std::string base = "IMG_" + std::to_string(5000 + i);
      const int kind = i % 3;  // a photo, a Live Photo, a clip
      p.files.push_back({base + (kind == 2 ? ".MOV" : ".HEIC"), {}});
      if (kind == 1) p.files.push_back({base + ".MOV", {}});
      for (auto& [name, data] : p.files) {
        data.resize(2000 + rng() % 60000);
        for (auto& c : data) c = static_cast<char>(rng());
        bytes += data.size();
        ++file_count;
      }
      photos.push_back(std::move(p));
    }
  }
};

// Each download from "iCloud" waits this long, on either device.
constexpr auto kFetchDelay = std::chrono::milliseconds(6);

// ---- the phone ------------------------------------------------------------------------------

struct phone_photos final : pb::source {
  const library& lib;
  std::atomic<int> exports{0};
  explicit phone_photos(const library& l) : lib(l) {}
  [[nodiscard]] std::vector<pb::item> items() const {
    std::vector<pb::item> out;
    for (const auto& p : lib.photos) {
      pb::item it;
      it.key = p.cloud;
      it.local_id = p.local_phone;
      const std::time_t t = static_cast<std::time_t>(p.taken);
      std::tm tmv{};
      localtime_r(&t, &tmv);
      it.year = tmv.tm_year + 1900;
      it.month = tmv.tm_mon + 1;
      it.day = tmv.tm_mday;
      it.taken = p.taken;
      for (std::size_t i = 0; i < p.files.size(); ++i) {
        const std::string& name = p.files[i].first;
        const bool clip = name.ends_with(".MOV");
        it.resources.push_back({i == 0 ? (clip ? "video" : "photo") : "live_video", name});
      }
      out.push_back(std::move(it));
    }
    return out;
  }
  mv::expected export_resource(const pb::item& it, std::size_t index, const std::string& path,
                               const mob::cancel_flag* cancel, int[3]) override {
    if (cancel && cancel->stopped()) return mv::err(mv::status::cancelled);
    for (const auto& p : lib.photos) {
      if (p.cloud != it.key) continue;
      std::this_thread::sleep_for(kFetchDelay);
      ++exports;
      write_file(path, p.files[index].second);
      return {};
    }
    return mv::err(mv::status::not_found);
  }
};

// ---- the Mac --------------------------------------------------------------------------------

struct mac_photos final : mb::source {
  const library& lib;
  std::atomic<int>* fetches;
  mac_photos(const library& l, std::atomic<int>* f) : lib(l), fetches(f) {}
  mv::result<std::vector<mb::asset_file>> enumerate(const std::atomic<bool>*) override {
    std::vector<mb::asset_file> out;
    for (const auto& p : lib.photos) {
      for (std::size_t i = 0; i < p.files.size(); ++i) {
        mb::asset_file f;
        f.id = "photos:" + p.local_mac;
        f.kind = i == 0 ? mb::file_kind::original : mb::file_kind::paired_video;
        f.filename = p.files[i].first;
        f.created_unix = p.taken;
        f.size = p.files[i].second.size();
        out.push_back(std::move(f));
      }
    }
    return out;
  }
  // Everything is in iCloud only: each file is fetched, as on a Mac that optimises storage.
  mv::result<std::string> local_file(const mb::asset_file&) override { return std::string(); }
  mv::expected fetch(const mb::asset_file& f, const std::string& tmp, const std::atomic<bool>* cancel) override {
    if (cancel && cancel->load()) return mv::err(mv::status::cancelled);
    for (const auto& p : lib.photos) {
      if ("photos:" + p.local_mac != f.id) continue;
      for (const auto& [name, data] : p.files) {
        if (name != f.filename) continue;
        std::this_thread::sleep_for(kFetchDelay);
        ++*fetches;
        write_file(tmp, data);
        return {};
      }
    }
    return mv::err(mv::status::not_found);
  }
};

// The Mac's server folder over its link: the calls shell/photos_backup_server.cpp makes through
// remote::library (exists, make_folder, add_file, remove), without the desktop's key store.
struct mac_server_folder final : mb::server_folder {
  mob::link_session& link;
  std::string root;
  mob::cancel_flag stop_flag;
  std::set<std::string> made;
  mac_server_folder(mob::link_session& l, std::string r) : link(l), root(std::move(r)) {}
  bool reachable() override { return static_cast<bool>(link.list(root, "")); }
  mv::result<bool> has(const std::string& place) override {
    auto st = link.stat(root, place);
    if (st) return true;
    if (st.error() == mv::status::not_found) return false;
    return mv::err(st.error());
  }
  void stop() noexcept override { stop_flag.stop = true; }
  mv::result<std::string> put(const std::string& local, const std::string& sub, const std::string& name,
                              const std::atomic<bool>*, const std::function<void(std::uint64_t)>& on_bytes) override {
    std::string done;
    for (std::size_t from = 0; from <= sub.size() && !sub.empty();) {
      const std::size_t slash = std::min(sub.find('/', from), sub.size());
      done = sub.substr(0, slash);
      from = slash + 1;
      if (made.insert(done).second) (void)link.make_folder(root, done);
    }
    std::uint64_t last = 0;
    serve::client::change_refused why;
    auto r = link.add_file(root, sub.empty() ? name : sub + "/" + name, local,
                           [&](std::uint64_t got, std::uint64_t) {
                             if (got > last && on_bytes) on_bytes(got - last);
                             last = std::max(last, got);
                           },
                           &stop_flag, &why);
    if (!r) return mv::err(r.error());
    const auto slash = r->rel.rfind('/');
    return slash == std::string::npos ? r->rel : r->rel.substr(slash + 1);
  }
  mv::expected trash(const std::string& place) override {
    auto r = link.remove(root, place);
    if (!r && r.error() != mv::status::not_found) return mv::err(r.error());
    return {};
  }
};

// ---- the server -----------------------------------------------------------------------------

struct nas {
  temp_root tmp;
  fs::path data = tmp.root / "data", backup = tmp.root / "backup";
  std::unique_ptr<dw::secrets::store> store;
  key32 access{}, identity{};
  std::unique_ptr<serve::server> srv;

  nas() {
    REQUIRE(sodium_init() >= 0);
    fs::create_directories(data);
    fs::create_directories(backup);
    REQUIRE(dw::secrets::owner_only_folder((data / "secrets").string()));
    store = dw::secrets::file_store((data / "secrets").string());
    REQUIRE(store);
    bool made = false;
    REQUIRE(serve::set_up(*store, identity, access, made));
    serve::server::options o;
    o.store = store.get();
    o.loopback_only = true;
    o.per_minute = 10000;
    o.per_source_pending = 8;
    o.max_pending = 32;
    o.cfg.port = 0;
    o.cfg.name = "NAS";
    serve::root_config b{kBackupRoot, "Photos backup", backup.string()};
    b.backup = true;
    b.limit = 1ull << 34;
    b.reserve = 0;
    o.cfg.roots.push_back(b);
    o.free_bytes = [](const std::string&) { return std::uint64_t{1} << 40; };
    o.may_write = [](const key32&) { return true; };
    o.make_listener = [] { auto l = dw::net::listen_internet(0, true, 32); REQUIRE(l); return std::move(*l); };
    o.udp = false;
    auto s = serve::server::start(o);
    REQUIRE(s);
    srv = std::move(*s);
  }
  void pair(const key32& device, const char* name) {
    key32 pub;
    crypto_scalarmult_base(pub.data(), device.data());
    auto devices = dw::known::load(*store);
    devices.push_back({name, pub});
    REQUIRE(dw::known::save(*store, devices));
  }
  mob::service_config config(const key32& device) const {
    mob::service_config c;
    c.local = "127.0.0.1:" + std::to_string(srv->port());
    c.public_name = "localhost:" + std::to_string(srv->port());
    c.identity = identity;
    c.access_key = access;
    c.device_key = device;
    return c;
  }
  std::uint64_t written_by(const key32& device) const {
    key32 pub;
    crypto_scalarmult_base(pub.data(), device.data());
    for (const auto& u : srv->usage()) {
      if (u.device == pub) return u.written;
    }
    return 0;
  }
};

// Every photo file in the backup folder (no housekeeping, no unfinished copies), by place.
std::map<std::string, std::string> files_under(const fs::path& root) {
  std::map<std::string, std::string> out;
  for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
    const std::string name = it->path().filename().string();
    if (it->is_directory() && name.starts_with(".")) {
      it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file() || name.starts_with(".")) continue;
    out[fs::relative(it->path(), root).generic_string()] = read_all(it->path());
  }
  return out;
}

// Watches the backup folder while the runs go: each file's bytes and time as first seen, and
// every later change of either (an overwrite, a restamp).
struct watcher {
  fs::path root;
  std::atomic<bool> stop{false};
  std::thread t;
  std::mutex m;
  std::map<std::string, std::pair<std::string, std::int64_t>> first;  // place -> hash, mtime
  int content_changes = 0, time_changes = 0;
  explicit watcher(fs::path r) : root(std::move(r)) {
    t = std::thread([this] {
      while (!stop.load()) {
        look();
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
      }
      look();
    });
  }
  void look() {
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
      const std::string name = it->path().filename().string();
      if (it->is_directory(ec) && name.starts_with(".")) {
        it.disable_recursion_pending();
        continue;
      }
      if (!it->is_regular_file(ec) || name.starts_with(".")) continue;
      auto st = mv::io::stat_path(it->path().string());
      if (!st) continue;
      const std::string bytes = read_all(it->path());
      const std::string h = mv::io::hash_bytes({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}).hex();
      const std::string place = fs::relative(it->path(), root).generic_string();
      std::lock_guard lock(m);
      auto [at, fresh] = first.try_emplace(place, h, st->mtime_unix);
      if (fresh) continue;
      if (at->second.first != h) {
        ++content_changes;
        at->second.first = h;
      }
      if (at->second.second != st->mtime_unix) {
        ++time_changes;
        at->second.second = st->mtime_unix;
      }
    }
  }
  ~watcher() {
    stop = true;
    if (t.joinable()) t.join();
  }
};

struct devices {
  nas n;
  key32 phone_key = random_key(), mac_key = random_key();
  temp_root phone_dir, mac_dir;
  library lib;
  phone_photos phone_src{lib};
  std::atomic<int> mac_fetches{0};
  std::unique_ptr<pb::ledger> ledger;
  explicit devices(int count) : lib(count, 42) {
    n.pair(phone_key, "iPhone");
    n.pair(mac_key, "MacBook");
    auto l = pb::ledger::open((phone_dir.root / "ledger.db").string());
    REQUIRE(l);
    ledger = std::move(*l);
  }

  pb::status_report run_phone(pb::layout folders) {
    mob::link_session link(n.config(phone_key));
    mob::route_report report;
    REQUIRE(link.connect(report));
    auto target = pb::link_target(link);
    pb::options o;
    o.library_id = kLibrary;
    o.root = kBackupRoot;
    o.folders = folders;
    o.scratch_dir = (phone_dir.root / "scratch").string();
    pb::engine e(o, *target, phone_src, *ledger);
    e.set_items(phone_src.items());
    mob::cancel_flag cancel;
    pb::status_report last;
    (void)e.run(&cancel, [&](const pb::status_report& s) { last = s; });
    return last;
  }

  mb::progress run_mac(mb::layout folders) {
    mob::link_session link(n.config(mac_key));
    mob::route_report report;
    REQUIRE(link.connect(report));
    mb::options o;
    o.destination = (mac_dir.root / "state").string();
    o.scratch = (mac_dir.root / "scratch").string();
    o.folders = folders;
    o.server = std::make_shared<mac_server_folder>(link, kBackupRoot);
    mb::engine e;
    REQUIRE(e.start(std::make_unique<mac_photos>(lib, &mac_fetches), std::move(o)));
    e.join();
    return e.snapshot();
  }

  struct together {
    pb::status_report phone;
    mb::progress mac;
  };
  together run_both(pb::layout phone_folders, mb::layout mac_folders) {
    together out;
    std::thread p([&] { out.phone = run_phone(phone_folders); });
    std::thread m([&] { out.mac = run_mac(mac_folders); });
    p.join();
    m.join();
    return out;
  }
};

// What ended up in the folder, measured against the library: a copy of each file, extra copies
// of the same bytes, and anything that is not one of the library's files at all.
struct tally {
  std::size_t files = 0, distinct = 0, extra_copies = 0, numbered = 0, foreign = 0;
  std::size_t undated = 0;  // a file whose time is not when its photo was taken
};
tally count_copies(const fs::path& root, const library& lib) {
  std::map<std::string, std::int64_t> known;  // bytes -> taken
  for (const auto& p : lib.photos) {
    for (const auto& f : p.files) known[f.second] = p.taken;
  }
  std::map<std::string, int> seen;
  tally t;
  for (const auto& [place, bytes] : files_under(root)) {
    ++t.files;
    const auto k = known.find(bytes);
    if (k == known.end()) ++t.foreign;
    const auto st = mv::io::stat_path((root / fs::path(place)).string());
    if (k != known.end() && (!st || st->mtime_unix != k->second)) ++t.undated;
    if (place.find(" (") != std::string::npos) ++t.numbered;
    if (++seen[bytes] > 1) ++t.extra_copies;
  }
  t.distinct = seen.size();
  return t;
}

}  // namespace

// What happens today, written down (docs/design/26 "The Mac and the iPhone at once"): each
// number is the behaviour measured, not a goal.
TEST_CASE("together: the Mac and the iPhone backing up one library at once, as they were", "[backup-together][.backup-together-before]") {
  for (const bool same_layout : {true, false}) {
    devices d(60);
    watcher w(d.n.backup);
    const auto r = same_layout ? d.run_both(pb::layout::year_month, mb::layout::year_month)
                               : d.run_both(pb::layout::year_month, mb::layout::year_day);  // each app's default
    w.stop = true;
    w.t.join();
    const tally t = count_copies(d.n.backup, d.lib);
    const std::uint64_t sent = d.n.written_by(d.phone_key) + d.n.written_by(d.mac_key);
    WARN("layouts " << (same_layout ? "the same" : "each app's default") << ": files " << t.files
                  << " distinct " << t.distinct << " extra copies " << t.extra_copies << " numbered " << t.numbered
                  << " foreign " << t.foreign << " undated " << t.undated << "; bytes sent " << sent << " of " << d.lib.bytes << " ("
                  << (100.0 * static_cast<double>(sent) / static_cast<double>(d.lib.bytes)) << "%)"
                  << "; downloads phone " << d.phone_src.exports.load() << " Mac " << d.mac_fetches.load() << " of "
                  << d.lib.file_count << "; overwrites " << w.content_changes << " restamps " << w.time_changes
                  << "; phone copied " << r.phone.copied << " Mac sent " << r.mac.done);
    CHECK(r.phone.now == pb::state::done);
    CHECK(r.mac.state == mb::run_state::done);
    CHECK(t.foreign == 0);
    CHECK(w.content_changes == 0);
  }
  // One after the other: the phone has backed everything up, then the Mac runs for the first time.
  devices d(60);
  const auto phone = d.run_phone(pb::layout::year_month);
  CHECK(phone.now == pb::state::done);
  const auto mac = d.run_mac(mb::layout::year_month);
  CHECK(mac.state == mb::run_state::done);
  const tally t = count_copies(d.n.backup, d.lib);
  WARN("the Mac after the phone: files " << t.files << " extra copies " << t.extra_copies << " undated " << t.undated
       << "; Mac sent " << d.n.written_by(d.mac_key) << " bytes; Mac downloads " << d.mac_fetches.load() << " of "
       << d.lib.file_count << "; Mac 'sent' " << mac.done);
}
