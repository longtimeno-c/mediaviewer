// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The phone's link and sync against a real `driftwire serve` on loopback
// (docs/plans/mobile.md M3, M4): pairing, the route race, signature and
// generation checks, resume, and the JPEG-512 cache. Filter with
// "[mobile-link]"; nothing here leaves 127.0.0.1 / ::1.
#include <sodium.h>

#include "catch_compat.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <map>
#include <future>
#include <fstream>
#include <memory>
#include <span>
#include <sqlite3.h>

#include "addons/ai/catalog.h"
#include "catalogue/packed.h"
#include "wire/known.h"
#include "wire/lock_pin.h"
#include "wire/pair_check.h"
#include "wire/secrets.h"
#include "wire/grants.h"
#include "wire/serve.h"
#include "wire/splice.h"
#include "addons/driftwire/transfer.h"
#include "io/content_hash.h"
#include "mobile/files.h"
#include "mobile/link.h"
#include "mobile/link_generation.h"
#include "emulated_path.h"
#include "mobile/link_payload.h"
#include "mobile/link_thumbs.h"
#include "mobile/mv_mobile_link.h"
#include "mobile/sample.h"
#include "mobile/sound_fetch.h"
#include "mobile/sound_tower.h"
#include "mobile/sync.h"
#include "mobile/testing.h"
#include "tcp_path.h"

namespace fs = std::filesystem;
namespace mob = mv::mobile;
namespace serve = mv::driftwire::serve;
namespace dw = mv::driftwire;
namespace catalog = mv::ai::catalog;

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

std::string sha256_hex(std::string_view text) {
  unsigned char h[crypto_hash_sha256_BYTES];
  crypto_hash_sha256(h, reinterpret_cast<const unsigned char*>(text.data()), text.size());
  return catalog::to_hex(std::span<const std::uint8_t>(h, sizeof h));
}

struct scratch {
  fs::path root;
  scratch() {
    root = fs::temp_directory_path() / ("mv_link_" + std::to_string(randombytes_random()));
    fs::create_directories(root);
  }
  ~scratch() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
};

struct publisher {
  std::vector<std::uint8_t> pub, secret;
  std::string library_id = "11111111-2222-3333-4444-555555555555";
  fs::path nas;  // the destination; .mediaviewer is under it
  fs::path work;
  std::vector<std::pair<std::string, std::string>> gen_files;  // more files in each generation (thumbs.idx)
  int assets = 1;  // catalog.db's rows: ids 1..assets
  bool packed = false;  // each big file's compressed copy beside it, named in its row (catalogue/packed.h)

  publisher(fs::path nas_dir, fs::path work_dir) : nas(std::move(nas_dir)), work(std::move(work_dir)) {
    auto [p, s] = catalog::make_keypair();
    pub = std::move(p);
    secret = std::move(s);
    fs::create_directories(nas);
  }

  // A hand-made generation through the real deliver() (the real signature and
  // layout); catalog.db holds the rows the link side reads.
  void publish(std::uint64_t generation, const std::string& payload = std::string(300000, 'x'),
               const std::vector<std::uint8_t>* other_secret = nullptr) {
    const fs::path gen = work / ("gen-" + std::to_string(generation));
    fs::create_directories(gen);
    make_catalog_db(gen / "catalog.db");
    write_file(gen / "extra.bin", payload + std::to_string(generation));
    for (const auto& [name, bytes] : gen_files) write_file(gen / name, bytes);
    json_manifest(gen, generation);
    catalog::deliver_options o;
    o.gen_dir = gen.string();
    o.destination = nas.string();
    o.library_id = library_id;
    o.generation = generation;
    o.now_unix = 1000000 + static_cast<std::int64_t>(generation);
    o.epoch = 1;
    o.public_key = pub;
    o.secret_key = other_secret ? *other_secret : secret;
    o.copy = [](const std::string& from, const std::string& to) -> mv::expected {
      std::error_code ec;
      fs::copy_file(from, to, ec);
      if (ec) return mv::err(mv::status::io);
      return {};
    };
    o.make_directories = [](const std::string& d) -> mv::expected {
      std::error_code ec;
      fs::create_directories(d, ec);
      if (ec) return mv::err(mv::status::io);
      return {};
    };
    catalog::control c;
    REQUIRE(catalog::deliver(o, c));
  }

  void make_catalog_db(const fs::path& path) {
    std::error_code ec;
    fs::remove(path, ec);
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
    REQUIRE(sqlite3_exec(db,
                         "CREATE TABLE assets(id INTEGER PRIMARY KEY, path TEXT, disk_path TEXT, size INTEGER, kind INTEGER, duration_ms INTEGER);"
                         "CREATE TABLE speech(start_ms INTEGER, end_ms INTEGER, asset_id INTEGER, text TEXT);"
                         "CREATE TABLE cues(start_ms INTEGER, asset_id INTEGER, kind INTEGER, text TEXT);"
                         "INSERT INTO assets VALUES(1, '/root-uuid/2024/pic.bin', NULL, 70000, 0, 0);"
                         "INSERT INTO speech VALUES(4200, 5000, 1, 'hello world');",
                         nullptr, nullptr, nullptr) == SQLITE_OK);
    for (int id = 2; id <= assets; ++id) {
      const std::string row = "INSERT INTO assets VALUES(" + std::to_string(id) + ", '/root-uuid/2024/pic" +
                              std::to_string(id) + ".bin', NULL, 70000, 0, 0);";
      REQUIRE(sqlite3_exec(db, row.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    sqlite3_close(db);
  }

  void json_manifest(const fs::path& gen, std::uint64_t generation) {
    std::string files = "[";
    bool first = true;
    std::vector<std::string> names{"catalog.db", "extra.bin"};
    for (const auto& [name, bytes] : gen_files) names.push_back(name);
    for (const std::string& name : names) {
      const auto text = read_all(gen / name);
      if (!first) files += ",";
      first = false;
      files += "{\"name\":\"" + std::string(name) + "\",\"size\":" + std::to_string(text.size()) + ",\"sha256\":\"" + sha256_hex(text) + "\"";
      const fs::path z = gen / (name + catalog::kPackedSuffix);
      std::error_code ec;
      fs::remove(z, ec);
      if (packed && text.size() >= catalog::kPackedMinBytes) {
        auto made = catalog::pack_file((gen / name).string(), z.string());
        REQUIRE(made);
        if (*made) {
          const auto ztext = read_all(z);
          files += ",\"packed\":{\"name\":\"" + name + catalog::kPackedSuffix + "\",\"size\":" + std::to_string(ztext.size()) +
                   ",\"sha256\":\"" + sha256_hex(ztext) + "\"}";
        }
      }
      files += "}";
    }
    files += "]";
    const std::string manifest =
        "{\"format\":1,\"library_id\":\"" + library_id + "\",\"epoch\":1,\"generation\":" + std::to_string(generation) +
        ",\"created\":123,\"assets\":1,\"roots\":[{\"id\":\"root-uuid\",\"share\":\"Photos\",\"sub\":\"\"}],\"files\":" + files + "}";
    write_file(gen / "manifest.json", manifest);
  }
};

// The service's side of each connection, counting what it sends: how far a read's window lets it
// run ahead of the phone.
class counting_link final : public dw::link {
 public:
  counting_link(std::unique_ptr<dw::link> inner, std::shared_ptr<std::atomic<std::uint64_t>> sent)
      : inner_(std::move(inner)), sent_(std::move(sent)) {}
  mv::expected write_all(std::span<const std::uint8_t> bytes) override {
    *sent_ += bytes.size();
    return inner_->write_all(bytes);
  }
  mv::result<std::size_t> read_some(std::span<std::uint8_t> into, int timeout_ms) override {
    return inner_->read_some(into, timeout_ms);
  }
  void shutdown() noexcept override { inner_->shutdown(); }
  dw::transport via() const noexcept override { return inner_->via(); }

 private:
  std::unique_ptr<dw::link> inner_;
  std::shared_ptr<std::atomic<std::uint64_t>> sent_;
};

// What becomes of each connection the service accepts (the benches: a long, lossy path).
using link_wrap = std::function<std::unique_ptr<dw::link>(std::unique_ptr<dw::link>)>;

class counting_listener final : public dw::net::listener {
 public:
  counting_listener(std::unique_ptr<dw::net::listener> inner, std::shared_ptr<std::atomic<std::uint64_t>> sent,
                    std::shared_ptr<link_wrap> path = nullptr)
      : inner_(std::move(inner)), sent_(std::move(sent)), path_(std::move(path)) {}
  std::uint16_t port() const noexcept override { return inner_->port(); }
  mv::result<std::unique_ptr<dw::link>> accept(int timeout_ms) override { return wrap(inner_->accept(timeout_ms)); }
  mv::result<std::unique_ptr<dw::link>> accept_from(int timeout_ms, dw::net::address& from) override {
    return wrap(inner_->accept_from(timeout_ms, from));
  }
  mv::result<std::unique_ptr<dw::link>> accept_endpoint(int timeout_ms, dw::net::address& from, std::uint16_t& peer_port) override {
    return wrap(inner_->accept_endpoint(timeout_ms, from, peer_port));
  }
  void shutdown() noexcept override { inner_->shutdown(); }

 private:
  mv::result<std::unique_ptr<dw::link>> wrap(mv::result<std::unique_ptr<dw::link>> l) {
    if (!l) return l;
    std::unique_ptr<dw::link> counted = std::make_unique<counting_link>(std::move(*l), sent_);
    if (path_ && *path_) return (*path_)(std::move(counted));
    return counted;
  }
  std::unique_ptr<dw::net::listener> inner_;
  std::shared_ptr<std::atomic<std::uint64_t>> sent_;
  std::shared_ptr<link_wrap> path_;
};

struct rig {
  scratch dir;
  fs::path data = dir.root / "data", photos = dir.root / "photos", catalogue_home = dir.root / "nas";
  std::unique_ptr<dw::secrets::store> store;
  key32 access{}, identity{}, device = random_key();
  std::unique_ptr<serve::server> srv;
  publisher pub{catalogue_home, dir.root / "work"};
  std::uint16_t port = 0;
  std::string payload;
  std::atomic<std::int64_t> fake_now{0};  // the service's unix seconds (0: the clock)
  std::shared_ptr<std::atomic<std::uint64_t>> served = std::make_shared<std::atomic<std::uint64_t>>(0);  // bytes the service sent
  std::shared_ptr<link_wrap> path = std::make_shared<link_wrap>();  // set: connections accepted after it go through it

  std::string photos_label = "Photos";
  std::string relay_address;  // the person's own relay, for start(): the service waits there
  bool phone_lock = false;     // for start(): the owner requires phones to lock the app
  std::optional<dw::lock_pin::verifier> phone_lock_pin;  // for start(): with this PIN
  // options::udp: off here, so `served` and `path` see every byte; the UDP tests turn it on.
  bool udp = false;

  // `publish_first` false: the share as the desktop leaves it when the folder is chosen and no
  // catalogue has been published yet (library.json only: file mode).
  explicit rig(std::size_t payload_bytes = 300000, std::string label = "Photos", bool publish_first = true)
      : payload(payload_bytes, 'x'), photos_label(std::move(label)) {
    REQUIRE(sodium_init() >= 0);
    fs::create_directories(data);
    fs::create_directories(photos);
    REQUIRE(dw::secrets::owner_only_folder((data / "secrets").string()));
    store = dw::secrets::file_store((data / "secrets").string());
    REQUIRE(store);
    bool made = false;
    REQUIRE(serve::set_up(*store, identity, access, made));
    REQUIRE(made);
    write_file(photos / "2024" / "pic.bin", std::string(70000, 'p'));
    if (publish_first) {
      pub.publish(1, payload);
    } else {
      write_file(catalogue_home / ".mediaviewer" / "library.json",
                 "{\"format\":1,\"library_id\":\"" + pub.library_id + "\",\"public_key\":\"" + catalog::to_hex(pub.pub) + "\"}");
    }
    start();
  }

  void start() {
    serve::server::options o;
    o.store = store.get();
    o.loopback_only = true;
    o.per_minute = 10000;
    o.per_source_pending = 8;
    o.max_pending = 32;
    o.cfg.port = 0;
    o.cfg.name = "NAS";
    o.cfg.roots.push_back({"a1a1a1a1a1a1a1a1", photos_label, photos.string()});
    o.cfg.roots.push_back({"c2c2c2c2c2c2c2c2", "Catalogue", (catalogue_home / ".mediaviewer").string()});
    o.cfg.relay = relay_address;
    o.cfg.phone_lock = phone_lock;
    o.cfg.phone_lock_pin = phone_lock_pin;
    o.udp = udp;
    o.make_listener = [sent = served, path = path]() -> std::unique_ptr<dw::net::listener> {
      auto l = dw::net::listen_internet(0, true, 32);
      REQUIRE(l);
      return std::make_unique<counting_listener>(std::move(*l), sent, path);
    };
    o.now_unix = [this] {
      const auto t = fake_now.load();
      return t != 0 ? t : static_cast<std::int64_t>(std::time(nullptr));
    };
    auto s = serve::server::start(o);
    REQUIRE(s);
    srv = std::move(*s);
    port = srv->port();
  }

  void pair_now() {
    const std::string code = serve::issue_pair_code(*store, 600, std::time(nullptr));
    mob::route_report report;
    REQUIRE(mob::pair_device(config(), code, report));
  }

  mob::service_config config() const {
    mob::service_config c;
    c.local = "127.0.0.1:" + std::to_string(port);
    c.public_name = "localhost:" + std::to_string(port);
    c.identity = identity;
    c.access_key = access;
    c.device_key = device;
    c.device_name = "Test iPhone";
    return c;
  }

  mob::sync_config sync_config() {
    mob::sync_config c;
    c.library_dir = (dir.root / "phone").string();
    c.library_id = pub.library_id;
    std::copy(pub.pub.begin(), pub.pub.end(), c.publisher_key.begin());
    return c;
  }
};

std::string payload_text(const rig& r, std::int64_t expires, const std::string& extra_code = "abc") {
  const std::string json =
      "{\"v\":1,\"library_id\":\"" + r.pub.library_id + "\",\"library_name\":\"Family\",\"publisher_key\":\"" +
      catalog::to_hex(r.pub.pub) + "\",\"service\":{\"local\":\"" + r.config().local + "\",\"public\":\"" + r.config().public_name +
      "\",\"identity\":\"" + catalog::to_hex(r.identity) + "\"},\"access_key\":\"" + catalog::to_hex(r.access) + "\",\"code\":\"" +
      extra_code + "\",\"expires\":" + std::to_string(expires) + "}";
  std::string b64(sodium_base64_ENCODED_LEN(json.size(), sodium_base64_VARIANT_URLSAFE_NO_PADDING), '\0');
  sodium_bin2base64(b64.data(), b64.size(), reinterpret_cast<const unsigned char*>(json.data()), json.size(),
                    sodium_base64_VARIANT_URLSAFE_NO_PADDING);
  b64.resize(std::strlen(b64.c_str()));
  return "mediaviewer://pair#" + b64;
}

}  // namespace

TEST_CASE("link payload: only a well-formed code of ours parses", "[mobile-link]") {
  rig r;
  const auto good = mob::parse_pair_payload(payload_text(r, 2000000000));
  REQUIRE(good);
  CHECK(good->library_name == "Family");
  key32 pub_key{};
  std::copy(r.pub.pub.begin(), r.pub.pub.end(), pub_key.begin());
  CHECK(good->fingerprint == dw::pairing_check(r.pub.library_id, pub_key, r.identity, r.access));
  CHECK(good->local == r.config().local);
  CHECK(good->identity == r.identity);

  CHECK_FALSE(mob::parse_pair_payload("https://example.com#abc"));
  CHECK_FALSE(mob::parse_pair_payload("mediaviewer://pair#!!!not-base64!!!"));
  CHECK_FALSE(mob::parse_pair_payload("mediaviewer://pair#"));
  // A wrong version, a short key, no service.
  const auto coded = [&](std::string json) {
    std::string b64(sodium_base64_ENCODED_LEN(json.size(), sodium_base64_VARIANT_URLSAFE_NO_PADDING), '\0');
    sodium_bin2base64(b64.data(), b64.size(), reinterpret_cast<const unsigned char*>(json.data()), json.size(),
                      sodium_base64_VARIANT_URLSAFE_NO_PADDING);
    b64.resize(std::strlen(b64.c_str()));
    return "mediaviewer://pair#" + b64;
  };
  CHECK_FALSE(mob::parse_pair_payload(coded(R"({"v":2})")));
  CHECK_FALSE(mob::parse_pair_payload(coded(R"({"v":1,"library_id":"x","library_name":"y","publisher_key":"abcd","access_key":"abcd","code":"c","expires":9,"service":{"local":"a:1","public":"b:2","identity":"abcd"}})")));
  // Random bytes never crash the parser.
  for (int i = 0; i < 2000; ++i) {
    std::string junk(randombytes_uniform(200), '\0');
    randombytes_buf(junk.data(), junk.size());
    (void)mob::parse_pair_payload("mediaviewer://pair#" + junk);
    (void)mob::parse_pair_payload(coded(junk));
  }

  mv_pair_info info;
  CHECK(mv_pair_parse(payload_text(r, std::time(nullptr) - 1).c_str(), std::time(nullptr), &info) == MV_LINK_EXPIRED);
  CHECK(mv_pair_parse(payload_text(r, std::time(nullptr) + 60).c_str(), std::time(nullptr), &info) == MV_LINK_OK);
  CHECK(std::string(info.fingerprint) == good->fingerprint);
  // Control and direction characters in a name are refused, as is a port of six digits.
  CHECK_FALSE(mob::parse_pair_payload(coded(R"({"v":1,"library_id":"x","library_name":"a\u202Eb","publisher_key":")" +
                                           catalog::to_hex(r.pub.pub) + R"(","access_key":")" + catalog::to_hex(r.access) +
                                           R"(","code":"c","expires":9,"service":{"local":"a:1","public":"","identity":")" +
                                           catalog::to_hex(r.identity) + R"("}})")));
  std::string host;
  std::uint16_t port = 0;
  CHECK_FALSE(mob::split_host_port("a:000080", host, port));
  CHECK(mob::split_host_port("[::1]:8080", host, port));
  CHECK(mv_pair_parse("nonsense", 0, &info) == MV_LINK_INVALID);
}

TEST_CASE("pairing check: 80 bits over the library, both keys and the access key", "[mobile-link]") {
  key32 a{}, b{}, c{};
  for (std::size_t i = 0; i < 32; ++i) {
    a[i] = static_cast<std::uint8_t>(i);
    b[i] = static_cast<std::uint8_t>(0x40 + i);
    c[i] = static_cast<std::uint8_t>(0x80 + i);
  }
  const std::string base = dw::pairing_check("lib", a, b, c);
  REQUIRE(base.size() == 19);  // 16 characters and three dashes
  CHECK(base[4] == '-');
  CHECK(base == dw::pairing_check("lib", a, b, c));
  CHECK(base == "VPBV-CGPD-2FSJ-CY83");  // the vector the desktop checks too (also from Python hashlib)
  CHECK(dw::pairing_check("lib-1", a, b, c) == "4M00-H4RW-ERX1-DFY2");  // the Mac branch's shared vector
  key32 flip = b;
  flip[31] ^= 1;
  CHECK(dw::pairing_check("lib", a, flip, c) != base);  // another service
  flip = c;
  flip[0] ^= 1;
  CHECK(dw::pairing_check("lib", a, b, flip) != base);  // another access key
  CHECK(dw::pairing_check("lib2", a, b, c) != base);
  CHECK(dw::pairing_check("lib", b, a, c) != base);
}

TEST_CASE("pairing: a good code once; a used code, a wrong service and no access key do not", "[mobile-link]") {
  rig r;
  const std::string code = serve::issue_pair_code(*r.store, 600, std::time(nullptr));
  REQUIRE_FALSE(code.empty());
  mob::route_report report;
  REQUIRE(mob::pair_device(r.config(), code, report));
  CHECK(r.srv->stats().paired == 1);
  CHECK_FALSE(report.address.empty());

  // A device already paired that pairs again (a re-scan) is answered, and spends nothing.
  mob::route_report again;
  CHECK(mob::pair_device(r.config(), "00000000000000000000000000000000", again));

  // Spent.
  mob::route_report twice;
  auto second = r.config();
  second.device_key = random_key();
  CHECK(mob::pair_device(second, code, twice).error() == mv::status::permission_denied);

  // It is on the list now: a real connection works, an unpaired key does not.
  mob::link_session s(r.config());
  mob::route_report connected;
  REQUIRE(s.connect(connected));
  auto roots = s.roots();
  REQUIRE(roots);
  CHECK(roots->size() == 2);

  mob::service_config stranger = r.config();
  stranger.device_key = random_key();
  mob::link_session s2(stranger);
  CHECK(s2.connect(connected).error() == mv::status::permission_denied);

  // A wrong pinned identity is refused and says so.
  mob::service_config wrong_id = r.config();
  wrong_id.identity = random_key();
  mob::link_session s3(wrong_id);
  mob::route_report bad;
  CHECK(s3.connect(bad).error() == mv::status::permission_denied);
  CHECK(std::any_of(bad.failures.begin(), bad.failures.end(),
                    [](const mob::route_failure& f) { return f.problem == mob::route_problem::wrong_service; }));

  // Without the access key: silence.
  mob::service_config no_key = r.config();
  no_key.access_key = random_key();
  mob::link_session s4(no_key);
  mob::route_report silent;
  CHECK(s4.connect(silent, nullptr, 1500).error() == mv::status::io);
}

TEST_CASE("pairing: a guest code gives a time, the link reports it, and its end is not a removal", "[mobile-link]") {
  rig r;
  const std::int64_t t0 = std::time(nullptr);
  r.fake_now = t0;
  serve::grants::limit gives;
  gives.for_s = 24 * 3600;
  const std::string code = serve::grants::issue_guest_code(*r.store, 600, gives, t0);
  REQUIRE_FALSE(code.empty());
  mob::route_report report;
  REQUIRE(mob::pair_device(r.config(), code, report));
  mob::link_session s(r.config());
  mob::route_report connected;
  REQUIRE(s.connect(connected));
  std::int64_t expires = 0;
  bool scoped = true;
  REQUIRE(s.grant(expires, scoped) == 1);
  CHECK(expires == t0 + gives.for_s);
  CHECK_FALSE(scoped);
  // An unlimited phone has none.
  rig other;
  other.pair_now();
  mob::link_session unlimited(other.config());
  REQUIRE(unlimited.connect(connected));
  CHECK(unlimited.grant(expires, scoped) == 0);
  mob::link_session never(other.config());
  CHECK(never.grant(expires, scoped) == -1);  // not connected: nothing known
  // The day ends: refused, and the route says the access ended, not that the phone was removed.
  r.fake_now = t0 + gives.for_s;
  mob::route_report ended;
  CHECK(s.reconnect(ended).error() == mv::status::permission_denied);
  CHECK(std::any_of(ended.failures.begin(), ended.failures.end(),
                    [](const mob::route_failure& f) { return f.problem == mob::route_problem::expired; }));
  CHECK(std::none_of(ended.failures.begin(), ended.failures.end(),
                     [](const mob::route_failure& f) { return f.problem == mob::route_problem::not_paired; }));
}

TEST_CASE("link: the owner's word that phones must lock the app reaches the phone", "[mobile-link]") {
  // docs/plans/mobile.md §12: the caps say it; with no live link the phone keeps what it last heard.
  rig open;
  open.pair_now();
  mob::link_session s(open.config());
  CHECK(s.lock_required() == -1);  // not connected: nothing known
  mob::route_report connected;
  REQUIRE(s.connect(connected));
  CHECK(s.lock_required() == 0);
  rig locked;
  locked.phone_lock = true;
  locked.srv.reset();
  locked.start();
  locked.pair_now();
  mob::link_session l(locked.config());
  REQUIRE(l.connect(connected));
  CHECK(l.lock_required() == 1);
  std::string verifier;
  CHECK(l.lock_pin(verifier) == 0);  // the lock, and no PIN (a host from before PINs)
  CHECK(s.lock_pin(verifier) == 0);
}

TEST_CASE("link: the library's lock PIN reaches the phone as a verifier it checks on its own", "[mobile-link]") {
  // docs/plans/mobile.md §12: the owner's desktop sends the service only the verifier; the phone
  // gets it in the caps and checks what is typed against it.
  const auto v = dw::lock_pin::make("246810", dw::lock_pin::kMinOps, dw::lock_pin::kMinMem);
  REQUIRE(v);
  rig r;
  r.phone_lock = true;
  r.phone_lock_pin = *v;
  r.srv.reset();
  r.start();
  r.pair_now();
  mob::link_session l(r.config());
  std::string verifier;
  CHECK(l.lock_pin(verifier) == -1);  // not connected: nothing known
  mob::route_report connected;
  REQUIRE(l.connect(connected));
  REQUIRE(l.lock_pin(verifier) == 1);
  CHECK(verifier.find("246810") == std::string::npos);
  CHECK(mv_lock_pin_check(verifier.c_str(), "246810") == 1);
  CHECK(mv_lock_pin_check(verifier.c_str(), "246811") == 0);
  CHECK(mv_lock_pin_check(verifier.c_str(), "") == 0);
  CHECK(mv_lock_pin_check("{}", "246810") == -1);
  CHECK(mv_lock_pin_check(nullptr, "246810") == -1);
}

TEST_CASE("link payload: a guest code's grant is read for the confirm screen", "[mobile-link]") {
  rig r;
  const std::string json =
      "{\"v\":1,\"library_id\":\"" + r.pub.library_id + "\",\"library_name\":\"Family\",\"publisher_key\":\"" +
      catalog::to_hex(r.pub.pub) + "\",\"service\":{\"local\":\"" + r.config().local + "\",\"public\":\"\",\"identity\":\"" +
      catalog::to_hex(r.identity) + "\"},\"access_key\":\"" + catalog::to_hex(r.access) +
      "\",\"code\":\"abc\",\"expires\":99999999999,\"grant\":{\"for_s\":604800,\"scoped\":false}}";
  std::string b64(sodium_base64_ENCODED_LEN(json.size(), sodium_base64_VARIANT_URLSAFE_NO_PADDING), '\0');
  sodium_bin2base64(b64.data(), b64.size(), reinterpret_cast<const unsigned char*>(json.data()), json.size(),
                    sodium_base64_VARIANT_URLSAFE_NO_PADDING);
  b64.resize(std::strlen(b64.c_str()));
  auto p = mob::parse_pair_payload("mediaviewer://pair#" + b64);
  REQUIRE(p);
  CHECK(p->grant_for_s == 604800);
  CHECK_FALSE(p->grant_scoped);
  // An unlimited code has none.
  auto plain = mob::parse_pair_payload(payload_text(r, 99999999999));
  REQUIRE(plain);
  CHECK(plain->grant_for_s == 0);
}

TEST_CASE("link race: a dead local address loses to the named public route", "[mobile-link]") {
  rig r;
  r.pair_now();
  mob::service_config c = r.config();
  c.local = "127.0.0.1:1";  // nothing listens
  c.public_name = "localhost:" + std::to_string(r.port);
  mob::link_session s(c);
  mob::route_report report;
  REQUIRE(s.connect(report));
  CHECK(report.over_internet);
  CHECK(report.address == c.public_name);
  CHECK_FALSE(report.failures.empty());

  mob::service_config dead = r.config();
  dead.local = "127.0.0.1:1";
  dead.public_name = "localhost:1";
  mob::link_session none(dead);
  mob::route_report nothing;
  CHECK_FALSE(none.connect(nothing));
  CHECK_FALSE(nothing.failures.empty());
}

TEST_CASE("link race: at home the LAN address wins over a public name that answers as fast or faster",
          "[mobile-link]") {
  // The owner's report (2026-12-14): a router that loops its own public address back answers as
  // fast as the server's LAN address, and a public winner sent every byte through the router.
  rig r;
  r.pair_now();

  SECTION("a LAN address that answered wins, even when its handshake outlasts the public delay") {
    // The LAN path is the slower of the two here (100 ms round trips against none): its
    // handshake's few round trips take longer than public_delay_ms (400 ms), as on a busy device
    // or a CI runner. It answered (TCP), so it is home: the public name waits for it. Before it
    // did, the public name won every time here (and with 25 ms round trips on a busy runner).
    // The rig's service listens on the IPv6 loopback (its public name is "localhost").
    mv::test::path_proxy lan({.address = "::1", .port = r.port}, 100, 0);
    REQUIRE(lan.ok());
    for (int i = 0; i < 3; ++i) {
      mob::service_config c = r.config();
      c.local = "127.0.0.1:" + std::to_string(lan.port());
      c.public_name = "localhost:" + std::to_string(r.port);
      mob::link_session s(c);
      mob::route_report report;
      REQUIRE(s.connect(report));
      CHECK_FALSE(report.over_internet);
      CHECK(report.address == c.local);
    }
  }

  SECTION("a LAN address that refuses does not hold the public name back") {
    mob::service_config c = r.config();
    c.local = "127.0.0.1:1";  // refused at once
    c.public_name = "localhost:" + std::to_string(r.port);
    c.public_delay_ms = 4000;
    mob::link_session s(c);
    mob::route_report report;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(s.connect(report, nullptr, 8000));
    CHECK(report.over_internet);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(3000));
  }

  SECTION("a LAN address that answers and then says nothing holds the public name back only a while") {
    // Another device at the LAN address: its port takes the connection (the OS's backlog; nobody
    // accepts) and never speaks. The public name starts 400 ms + 2 s in, not at the LAN's
    // handshake deadline (8 s).
    auto silent = dw::net::listen(true);
    REQUIRE(silent);
    mob::service_config c = r.config();
    c.local = "127.0.0.1:" + std::to_string((*silent)->port());
    c.public_name = "localhost:" + std::to_string(r.port);
    mob::link_session s(c);
    mob::route_report report;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(s.connect(report, nullptr, 8000));
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(report.over_internet);
    CHECK(took >= std::chrono::milliseconds(2000));
    CHECK(took < std::chrono::milliseconds(6000));
  }
}

TEST_CASE("sync: copy, hash check, install, resume, signatures and generations", "[mobile-link]") {
  rig r(16 * 1024 * 1024);  // bigger than a whole-file pull's 8 MB window, so a drop can land mid-file
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));

  auto cfg = r.sync_config();
  const fs::path library = cfg.library_dir;

  auto plan = mob::check_catalogue(s, cfg);
  REQUIRE(plan.outcome == mob::sync_outcome::copy_available);
  CHECK(plan.generation == 1);
  CHECK(plan.total_bytes > 0);
  CHECK(plan.done_bytes == 0);
  CHECK_FALSE(fs::exists(library / "installed.json"));  // check touches nothing

  SECTION("cancelled mid-copy resumes without starting again, and nothing is installed meanwhile") {
    mob::cancel_flag stop;
    std::uint64_t seen = 0;
    auto out = mob::copy_catalogue(s, cfg, plan, [&](std::uint64_t done, std::uint64_t) {
      seen = done;
      if (done > 8192) stop.stop.store(true);
    }, &stop);
    CHECK(out == mob::sync_outcome::cancelled);
    CHECK_FALSE(fs::exists(library / "installed.json"));
    auto again = mob::check_catalogue(s, cfg);
    REQUIRE(again.outcome == mob::sync_outcome::copy_available);
    CHECK(again.done_bytes >= 8192);
    CHECK(again.done_bytes <= again.total_bytes);
    CHECK(seen >= 8192);
    std::uint64_t first_done = 0;
    auto finished = mob::copy_catalogue(s, cfg, again, [&](std::uint64_t done, std::uint64_t) {
      if (first_done == 0) first_done = done;
    }, nullptr);
    REQUIRE(finished == mob::sync_outcome::installed);
    CHECK(first_done >= again.done_bytes);
    CHECK(mob::check_catalogue(s, cfg).outcome == mob::sync_outcome::up_to_date);
  }

  SECTION("the service going away mid-copy (airplane mode) leaves nothing half-installed, and the next run resumes") {
    // One link: the stop below runs inside the progress call, and lanes would bring the rest
    // meanwhile. Every lane going away: "sync: when every lane goes ...".
    cfg.lanes = 1;
    std::atomic<bool> stopped{false};
    auto out = mob::copy_catalogue(s, cfg, plan, [&](std::uint64_t done, std::uint64_t) {
      if (done > 64 * 1024 && !stopped.exchange(true)) r.srv->stop();
    }, nullptr);
    CHECK(out == mob::sync_outcome::unreachable);
    CHECK_FALSE(fs::exists(library / "installed.json"));
    r.start();  // the same keys and files, a new port
    mob::link_session s2(r.config());
    mob::route_report rep2;
    REQUIRE(s2.connect(rep2));
    auto cfg2 = r.sync_config();
    auto again = mob::check_catalogue(s2, cfg2);
    REQUIRE(again.outcome == mob::sync_outcome::copy_available);
    CHECK(again.done_bytes > 0);
    auto finished = mob::copy_catalogue(s2, cfg2, again, nullptr, nullptr);
    REQUIRE(finished == mob::sync_outcome::installed);
  }

  SECTION("installed files match the manifest, and an old or forged current.json is refused") {
    REQUIRE(mob::copy_catalogue(s, cfg, plan, nullptr, nullptr) == mob::sync_outcome::installed);
    auto installed = mob::read_installed(cfg.library_dir);
    REQUIRE(installed);
    CHECK(installed->generation == 1);
    const fs::path gen = library / "gen" / installed->dir;
    CHECK(fs::exists(gen / "catalog.db"));
    CHECK(fs::exists(gen / "manifest.json"));
    const std::string db_text = read_all(gen / "catalog.db");
    CHECK(db_text.size() > 0);

    // A newer generation installs; keep the old signed current.json to replay.
    const fs::path base = r.catalogue_home / ".mediaviewer";
    const std::string old_current = read_all(base / "current.json");
    r.pub.publish(2, r.payload);
    fs::create_directories(library / "engine" / "1-1");  // search's work folder for generation 1
    fs::create_directories(library / "engine" / "1-1+sound");  // and the one with sound search's model
    auto next = mob::check_catalogue(s, cfg);
    REQUIRE(next.outcome == mob::sync_outcome::copy_available);
    REQUIRE(mob::copy_catalogue(s, cfg, next, nullptr, nullptr) == mob::sync_outcome::installed);
    installed = mob::read_installed(cfg.library_dir);
    REQUIRE(installed->generation == 2);
    CHECK(installed->high_generation == 2);
    CHECK_FALSE(fs::exists(library / "gen" / "1-1"));
    CHECK_FALSE(fs::exists(library / "engine" / "1-1"));
    CHECK_FALSE(fs::exists(library / "engine" / "1-1+sound"));

    // Lower generation, correctly signed: refused, and the catalogue stays.
    write_file(base / "current.json", old_current);
    auto refused = mob::check_catalogue(s, cfg);
    CHECK(refused.outcome == mob::sync_outcome::older_refused);
    CHECK(mob::read_installed(cfg.library_dir)->generation == 2);
    CHECK(fs::exists(library / "gen" / "1-2"));

    // Signed by someone else: refused, and it says "rejected".
    r.pub.publish(3, r.payload);  // a fresh real generation
    const std::string good_current = read_all(base / "current.json");
    auto [other_pub, other_secret] = catalog::make_keypair();
    (void)other_pub;
    r.pub.publish(4, std::string(100, 'y'), &other_secret);  // deliver signs what it is given
    auto wrong = mob::check_catalogue(s, cfg);
    CHECK(wrong.outcome == mob::sync_outcome::rejected);
    CHECK(mob::read_installed(cfg.library_dir)->generation == 2);
    write_file(base / "current.json", good_current);
    CHECK(mob::check_catalogue(s, cfg).outcome == mob::sync_outcome::copy_available);
  }

  SECTION("a tampered file in the signed manifest is refused") {
    // current.json and the manifest stay valid; a byte of the file changes.
    const fs::path gen = r.catalogue_home / ".mediaviewer" / "gen" / "000001";
    auto text = read_all(gen / "extra.bin");
    text[10] = 'Z';
    write_file(gen / "extra.bin", text);
    auto out = mob::copy_catalogue(s, cfg, plan, nullptr, nullptr);
    CHECK(out == mob::sync_outcome::rejected);
    CHECK_FALSE(fs::exists(library / "installed.json"));
  }
}

TEST_CASE("the generation view reads files and moments from catalog.db", "[mobile-link]") {
  rig r;
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  auto cfg = r.sync_config();
  auto plan = mob::check_catalogue(s, cfg);
  REQUIRE(mob::copy_catalogue(s, cfg, plan, nullptr, nullptr) == mob::sync_outcome::installed);
  const auto dir = (fs::path(cfg.library_dir) / "gen" / mob::read_installed(cfg.library_dir)->dir).string();
  auto view = mob::generation_view::open(dir);
  REQUIRE(view);
  const auto f = (*view)->file(1);
  REQUIRE(f);
  CHECK(f->uuid == "root-uuid");
  CHECK(f->rel == "2024/pic.bin");
  CHECK((*view)->roots().at("root-uuid").share == "Photos");
  const auto moments = (*view)->moments(1);
  REQUIRE(moments.size() == 1);
  CHECK(moments[0].text == "hello world");
  CHECK_FALSE((*view)->file(999));
}

TEST_CASE("the C ABI reads an original, and says when no service folder matches its share", "[mobile-link]") {
  const auto open_synced = [](rig& r) {
    r.pair_now();
    const auto cfg = r.sync_config();
    const auto service = r.config();
    const std::string cache = (r.dir.root / "thumbs").string();
    mv_link_config c{};
    c.library_dir = cfg.library_dir.c_str();
    c.cache_dir = cache.c_str();
    c.library_id = cfg.library_id.c_str();
    c.local = service.local.c_str();
    c.public_name = service.public_name.c_str();
    c.device_name = service.device_name.c_str();
    c.identity = service.identity.data();
    c.access_key = service.access_key.data();
    c.device_key = service.device_key.data();
    c.publisher_key = cfg.publisher_key.data();
    mv_mobile_link* l = mv_link_open(&c);
    REQUIRE(l);
    mv_route_report report{};
    REQUIRE(mv_link_connect(l, nullptr, &report) == MV_LINK_OK);
    mv_sync_report sync{};
    REQUIRE(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_OK);
    return l;
  };
  std::string got;
  const mv_sink_fn collect = [](void* ctx, uint64_t, const uint8_t* data, size_t size) -> int32_t {
    static_cast<std::string*>(ctx)->append(reinterpret_cast<const char*>(data), size);
    return 1;
  };

  SECTION("a folder labelled with the share's name") {
    rig r;
    auto* l = open_synced(r);
    CHECK(mv_asset_folder_check(l, 1) == MV_LINK_OK);
    CHECK(mv_file_read(l, 1, 0, UINT64_MAX, 0, nullptr, collect, &got) == MV_LINK_OK);
    CHECK(got == std::string(70000, 'p'));
    // An album's item names it by the service folder and path, and finds it again.
    char root[64], rel[256];
    REQUIRE(mv_asset_place(l, 1, root, sizeof root, rel, sizeof rel) == MV_LINK_OK);
    int64_t asset = 0;
    REQUIRE(mv_asset_find(l, root, rel, &asset) == MV_LINK_OK);
    CHECK(asset == 1);
    // The server's id in remote: names is the desktop's: 8 bytes of BLAKE2b over the service key.
    char server[17];
    REQUIRE(mv_link_server_id(l, server, sizeof server) == MV_LINK_OK);
    unsigned char h[8];
    const auto key = r.config().identity;
    crypto_generichash(h, sizeof h, key.data(), key.size(), nullptr, 0);
    char want[17];
    for (int i = 0; i < 8; ++i) std::snprintf(want + 2 * i, 3, "%02x", h[i]);
    CHECK(std::string(server) == want);
    CHECK(mv_link_server_id(l, server, 16) == MV_LINK_INVALID);
    mv_link_close(l);
  }
  SECTION("two copies at once: one copies, the other finds it done") {
    rig r(6 * 1024 * 1024);
    r.pair_now();
    const auto cfg = r.sync_config();
    const auto service = r.config();
    const std::string cache = (r.dir.root / "thumbs").string();
    mv_link_config c{};
    c.library_dir = cfg.library_dir.c_str();
    c.cache_dir = cache.c_str();
    c.library_id = cfg.library_id.c_str();
    c.local = service.local.c_str();
    c.public_name = service.public_name.c_str();
    c.device_name = service.device_name.c_str();
    c.identity = service.identity.data();
    c.access_key = service.access_key.data();
    c.device_key = service.device_key.data();
    c.publisher_key = cfg.publisher_key.data();
    mv_mobile_link* l = mv_link_open(&c);
    REQUIRE(l);
    int32_t a = -1, b = -1;
    std::thread first([&] { mv_sync_report rep{}; a = mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &rep); });
    std::thread second([&] { mv_sync_report rep{}; b = mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &rep); });
    first.join();
    second.join();
    CHECK(((a == MV_LINK_OK && b == MV_LINK_UP_TO_DATE) || (a == MV_LINK_UP_TO_DATE && b == MV_LINK_OK)));
    const auto installed = mob::read_installed(cfg.library_dir);
    REQUIRE(installed);
    CHECK(fs::exists(fs::path(cfg.library_dir) / "gen" / installed->dir / "catalog.db"));
    mv_link_close(l);
  }
  SECTION("a catalogue folder's place on the service, for its other files") {
    rig r(300000, "Pictures");
    auto* l = open_synced(r);
    char root[64], rel[256];
    REQUIRE(mv_files_folder_place(l, "/root-uuid/2024", root, sizeof root, rel, sizeof rel) == MV_LINK_OK);
    CHECK(std::string(root) == "a1a1a1a1a1a1a1a1");
    CHECK(std::string(rel) == "2024");
    REQUIRE(mv_files_folder_place(l, "/root-uuid", root, sizeof root, rel, sizeof rel) == MV_LINK_OK);
    CHECK(std::string(rel).empty());
    CHECK(mv_files_folder_place(l, "/other-uuid/2024", root, sizeof root, rel, sizeof rel) == MV_LINK_NOT_FOUND);
    CHECK(mv_files_folder_place(l, "/root-uuid/../x", root, sizeof root, rel, sizeof rel) == MV_LINK_INVALID);
    CHECK(mv_files_folder_place(l, "/root-uuid/2024", root, 4, rel, sizeof rel) == MV_LINK_INVALID);
    mv_link_close(l);
  }
  SECTION("a catalogue item's place on the service, for changing it from the catalogue") {
    rig r(300000, "Pictures");
    auto* l = open_synced(r);
    char root[64], rel[256];
    REQUIRE(mv_asset_place(l, 1, root, sizeof root, rel, sizeof rel) == MV_LINK_OK);
    CHECK(std::string(root) == "a1a1a1a1a1a1a1a1");
    CHECK(std::string(rel) == "2024/pic.bin");
    CHECK(mv_asset_place(l, 999, root, sizeof root, rel, sizeof rel) == MV_LINK_NOT_FOUND);
    CHECK(mv_asset_place(l, 1, root, 4, rel, sizeof rel) == MV_LINK_INVALID);
    CHECK(mv_asset_place(l, 1, root, sizeof root, rel, 4) == MV_LINK_INVALID);
    // The reverse, for an album's item (mv_mobile_albums.h): the same place names the same asset.
    int64_t asset = 0;
    REQUIRE(mv_asset_find(l, "a1a1a1a1a1a1a1a1", "2024/pic.bin", &asset) == MV_LINK_OK);
    CHECK(asset == 1);
    CHECK(mv_asset_find(l, "a1a1a1a1a1a1a1a1", "2024/gone.bin", &asset) == MV_LINK_NOT_FOUND);
    CHECK(mv_asset_find(l, "b2b2b2b2b2b2b2b2", "2024/pic.bin", &asset) == MV_LINK_NOT_FOUND);
    CHECK(mv_asset_find(l, "a1a1a1a1a1a1a1a1", "", &asset) == MV_LINK_INVALID);
    mv_link_close(l);
  }
  SECTION("a folder labelled something else that holds the file is found by its path") {
    rig r(300000, "Pictures");
    auto* l = open_synced(r);
    CHECK(mv_asset_folder_check(l, 1) == MV_LINK_OK);
    CHECK(mv_file_read(l, 1, 0, UINT64_MAX, 0, nullptr, collect, &got) == MV_LINK_OK);
    CHECK(got == std::string(70000, 'p'));
    mv_link_close(l);
  }
  SECTION("a file in no folder the service shares is said to be missing, not gone") {
    rig r(300000, "Pictures");
    auto* l = open_synced(r);
    fs::remove(r.photos / "2024" / "pic.bin");
    CHECK(mv_asset_folder_check(l, 1) == MV_LINK_NO_FOLDER);
    CHECK(mv_file_read(l, 1, 0, UINT64_MAX, 0, nullptr, collect, &got) == MV_LINK_NO_FOLDER);
    CHECK(got.empty());
    mv_link_close(l);
  }
}

TEST_CASE("link: a live link is kept on connect, and a reconnect lets reads finish on the old one", "[mobile-link]") {
  rig r(6 * 1024 * 1024);
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  const std::string file = "gen/000001/extra.bin";
  const auto expected_size = r.payload.size() + 1;
  for (const bool swap : {false, true}) {
    std::atomic<std::uint64_t> got{0};
    std::atomic<bool> started{false};
    mv::expected done = mv::err(mv::status::internal);
    std::thread reader([&] {
      done = s.read_range("c2c2c2c2c2c2c2c2", file, 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t> b) {
        got += b.size();
        started = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return true;
      }, nullptr, false);
    });
    while (!started) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    mob::route_report again;
    // The foreground and a network change, in the middle of a read.
    if (swap) {
      REQUIRE(s.reconnect(again));
    } else {
      REQUIRE(s.connect(again));
    }
    reader.join();
    CHECK(done);
    CHECK(got.load() == expected_size);
  }
}

TEST_CASE("link: a whole-file pull lets the service run further ahead than a viewer's read", "[mobile-link]") {
  // A download's speed is its window over the round trip: with 1 MB, Wi-Fi's 20 ms caps it near
  // 30 MB/s. Held on its first chunk, a bulk read must let the service send well past 1 MB.
  rig r(24 * 1024 * 1024);
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  const std::uint64_t before = r.served->load();
  std::uint64_t ahead = 0;
  auto done = s.read_range("c2c2c2c2c2c2c2c2", "gen/000001/extra.bin", 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t>) {
    // No credit goes back while this chunk is held: what arrives is what the opening window allowed.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (r.served->load() - before < 4u * 1024 * 1024 && std::chrono::steady_clock::now() < until) {
      std::this_thread::yield();
    }
    ahead = r.served->load() - before;
    return false;
  }, nullptr, true);
  CHECK_FALSE(done);  // stopped by the sink
  CHECK(ahead >= 4u * 1024 * 1024);
}

TEST_CASE("link: readers after a drop share one new connection", "[mobile-link]") {
  rig r;
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  s.disconnect();
  std::atomic<int> ok{0};
  std::vector<std::thread> readers;
  for (int i = 0; i < 60; ++i) {  // more than the service's 32 streams a session
    readers.emplace_back([&] {
      if (s.stat("c2c2c2c2c2c2c2c2", "current.json")) ++ok;
    });
  }
  for (auto& t : readers) t.join();
  CHECK(ok.load() == 60);
}

TEST_CASE("link: Forget cuts reads on a swapped-out client and wakes readers waiting for a stream", "[mobile-link]") {
  rig r(6 * 1024 * 1024);
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  const std::string file = "gen/000001/extra.bin";
  std::atomic<int> finished{0}, started{0}, whole{0};
  std::vector<std::thread> readers;
  // 40 slow reads: 31 hold every stream the client allows, the rest wait for one.
  for (int i = 0; i < 40; ++i) {
    readers.emplace_back([&] {
      bool counted = false;
      const auto read = s.read_range("c2c2c2c2c2c2c2c2", file, 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t>) {
        if (!counted) {
          counted = true;
          ++started;
        }
        // 24 chunks of 256 KB: a whole file takes 3.6 s, far past the Forget below.
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        return true;
      }, nullptr, false);
      if (read) ++whole;
      ++finished;
    });
  }
  for (int i = 0; i < 500 && started.load() < 31; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(started.load() == 31);  // never more than 31 at once
  mob::route_report again;
  REQUIRE(s.reconnect(again));  // the 31 now run on a client that is no longer the live one
  s.shut_down();
  for (auto& t : readers) t.join();
  CHECK(finished.load() == 40);
  // Cut, not run to the end: no reader got its whole file. (This was a 3 s wall-clock
  // bound, which a loaded macOS runner missed at 3.26 s.)
  CHECK(whole.load() == 0);
  CHECK_FALSE(s.connect(again));  // and nothing connects again
}

TEST_CASE("link: Forget alone wakes a reader waiting for a stream, while every stream is held", "[mobile-link]") {
  rig r;
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  // 31 reads whose sinks do not return until released: their streams never end by themselves.
  std::mutex hold_m;
  std::condition_variable hold_cv;
  bool release = false;
  std::atomic<int> holding{0};
  std::vector<std::thread> holders;
  for (int i = 0; i < 31; ++i) {
    holders.emplace_back([&] {
      bool first = true;
      (void)s.read_range("c2c2c2c2c2c2c2c2", "current.json", 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t>) {
        if (first) {
          first = false;
          ++holding;
          std::unique_lock lock(hold_m);
          hold_cv.wait(lock, [&] { return release; });
        }
        return true;
      }, nullptr, false);
    });
  }
  for (int i = 0; i < 500 && holding.load() < 31; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  REQUIRE(holding.load() == 31);
  auto waiter = std::async(std::launch::async, [&] {
    return s.read_range("c2c2c2c2c2c2c2c2", "current.json", 0, UINT64_MAX,
                        [](std::uint64_t, std::span<const std::uint8_t>) { return true; }, nullptr, false);
  });
  CHECK(waiter.wait_for(std::chrono::milliseconds(300)) == std::future_status::timeout);  // no stream is free
  s.shut_down();
  // shut_down alone must wake it: the 31 still hold their streams.
  const bool woke = waiter.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  {
    std::lock_guard lock(hold_m);
    release = true;  // released either way, so a regression fails here instead of hanging
  }
  hold_cv.notify_all();
  for (auto& t : holders) t.join();
  if (!woke) FAIL("shut_down did not wake a reader waiting for a stream");
  CHECK_FALSE(waiter.get());
}

TEST_CASE("link: Forget cuts reads on a client dropped after an error", "[mobile-link]") {
  rig r(6 * 1024 * 1024);
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  std::atomic<bool> started{false};
  std::atomic<std::uint64_t> got{0};
  mv::expected read = {};
  std::thread reader([&] {
    read = s.read_range("c2c2c2c2c2c2c2c2", "gen/000001/extra.bin", 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t> b) {
      started = true;
      got += b.size();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      return true;
    }, nullptr, false);
  });
  while (!started) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  // An io error on another request drops the client from live_ while the read above still runs on it.
  s.drop_for_test();
  s.shut_down();
  reader.join();
  // Cut, not finished: what Forget did is visible in the result, not in how long it took.
  CHECK_FALSE(read);
  CHECK(got.load() < r.payload.size());
}

TEST_CASE("sync: bytes stop when they may not move, resume when they may, and a half-done install finishes", "[mobile-link]") {
  rig r(6 * 1024 * 1024);
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  auto cfg = r.sync_config();
  const fs::path library = cfg.library_dir;

  // Mobile data from the start: nothing moves.
  auto plan = mob::check_catalogue(s, cfg);
  REQUIRE(plan.outcome == mob::sync_outcome::copy_available);
  std::uint64_t moved = 0;
  auto out = mob::copy_catalogue(s, cfg, plan, [&](std::uint64_t d, std::uint64_t) { moved = d; }, nullptr, [] { return false; });
  CHECK(out == mob::sync_outcome::waiting);
  CHECK(moved == 0);

  // Wi-Fi goes away in the middle: it stops there, and nothing is installed.
  std::atomic<bool> on_wifi{true};
  plan = mob::check_catalogue(s, cfg);
  out = mob::copy_catalogue(s, cfg, plan, [&](std::uint64_t d, std::uint64_t) {
    moved = d;
    if (d > 1024 * 1024) on_wifi = false;
  }, nullptr, [&] { return on_wifi.load(); });
  CHECK(out == mob::sync_outcome::waiting);
  CHECK(moved < 3 * 1024 * 1024);
  CHECK_FALSE(fs::exists(library / "installed.json"));

  // Back on Wi-Fi: it picks up and installs.
  plan = mob::check_catalogue(s, cfg);
  CHECK(plan.done_bytes > 1024 * 1024);
  REQUIRE(mob::copy_catalogue(s, cfg, plan, nullptr, nullptr, [] { return true; }) == mob::sync_outcome::installed);

  // A crash after the folder's rename and before the record's: no second download.
  fs::remove(library / "installed.json");
  plan = mob::check_catalogue(s, cfg);
  REQUIRE(plan.outcome == mob::sync_outcome::copy_available);
  moved = 0;
  CHECK(mob::copy_catalogue(s, cfg, plan, [&](std::uint64_t d, std::uint64_t) { moved = std::max(moved, d - plan.done_bytes); },
                            nullptr) == mob::sync_outcome::installed);
  CHECK(moved == 0);
  CHECK(mob::read_installed(cfg.library_dir)->generation == 1);
}

namespace {

// The NAS's catalogue folder read straight from disk in 256 KB chunks, as the service hands it
// over, and as many more lanes as `lanes` (open_lane): what a copy spreads over, and what it was
// handed on each.
struct lane_record {
  std::mutex m;
  std::condition_variable cv;
  int lanes = 0;                   // still to hand out
  int opened = 0;
  int active = 0;                  // reads of `gate_rel` running now
  std::string gate_rel;            // a read of this waits (10 s at most) until another runs beside it
  bool overlapped = false;
  int drop_lane = -1;              // this lane's first read of `gate_rel` ends with io after drop_after bytes
  std::uint64_t drop_after = 0;
  bool dropped = false;
  bool drop_all = false;           // every read of `gate_rel` ends so
  // Reads of `gate_rel` from this offset on wait (10 s at most) until `released`.
  std::uint64_t hold_from = UINT64_MAX;
  bool released = false;
  // A service from before: the first `wave` lane opens arrive together, and past
  // `host_pending` of them the rest are closed unanswered (0: no such limit).
  int wave = 0, host_pending = 0, arrived = 0, left_wave = 0, refused = 0;
  bool wave_over = false;
  std::map<std::string, std::vector<std::pair<std::uint64_t, std::uint64_t>>> handed;  // rel: [from, to)
  std::uint64_t handed_bytes(const std::string& rel) {
    std::uint64_t n = 0;
    for (const auto& [a, b] : handed[rel]) n += b - a;
    return n;
  }
  std::uint64_t first_offset(const std::string& rel) {
    std::uint64_t first = UINT64_MAX;
    for (const auto& [a, b] : handed[rel]) first = std::min(first, a);
    return first;
  }
};

class disk_remote final : public mob::remote_file {
 public:
  disk_remote(fs::path root, std::shared_ptr<lane_record> rec, int id = 0)
      : root_(std::move(root)), rec_(std::move(rec)), id_(id) {}
  mv::result<std::vector<serve::root_info>> roots() override { return std::vector<serve::root_info>{}; }
  mv::result<std::vector<serve::list_entry>> list(const std::string&, const std::string&) override {
    return std::vector<serve::list_entry>{};
  }
  mv::result<serve::stat_info> stat(const std::string&, const std::string&) override { return serve::stat_info{}; }
  mv::expected read_range(const std::string&, const std::string& rel, std::uint64_t at, std::uint64_t length,
                          const mob::byte_sink& sink, const mob::cancel_flag* cancel, bool) override {
    std::ifstream f(root_ / rel, std::ios::binary);
    if (!f) return mv::err(mv::status::not_found);
    f.seekg(0, std::ios::end);
    const auto size = static_cast<std::uint64_t>(f.tellg());
    const std::uint64_t end = length > size - std::min(at, size) ? size : at + length;
    const bool gated = rel == rec_->gate_rel;
    bool drop = false;
    if (gated) {
      std::unique_lock l(rec_->m);
      ++rec_->active;
      rec_->cv.notify_all();
      if (!rec_->overlapped) rec_->cv.wait_for(l, std::chrono::seconds(10), [&] { return rec_->active >= 2; });
      if (rec_->active >= 2) rec_->overlapped = true;
      drop = rec_->drop_all || (id_ == rec_->drop_lane && !rec_->dropped);
      if (at >= rec_->hold_from) rec_->cv.wait_for(l, std::chrono::seconds(10), [&] { return rec_->released; });
    }
    const auto leave = [&] {
      if (!gated) return;
      std::lock_guard l(rec_->m);
      --rec_->active;
    };
    std::vector<char> buf(256 * 1024);
    std::uint64_t sent = 0;
    for (std::uint64_t pos = at; pos < end;) {
      if (cancel && cancel->stopped()) {
        leave();
        return mv::err(mv::status::cancelled);
      }
      if (drop && sent >= rec_->drop_after) {
        std::lock_guard l(rec_->m);
        rec_->dropped = true;
        --rec_->active;
        return mv::err(mv::status::io);
      }
      const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), end - pos));
      f.seekg(static_cast<std::streamoff>(pos));
      f.read(buf.data(), static_cast<std::streamsize>(n));
      {
        std::lock_guard l(rec_->m);
        rec_->handed[rel].push_back({pos, pos + n});
      }
      if (!sink(pos, std::span(reinterpret_cast<const std::uint8_t*>(buf.data()), n))) {
        leave();
        return mv::err(mv::status::cancelled);
      }
      pos += n;
      sent += n;
    }
    leave();
    return {};
  }
  std::unique_ptr<mob::remote_file> open_lane(const mob::cancel_flag*) override {
    std::unique_lock l(rec_->m);
    if (rec_->wave > 0 && !rec_->wave_over) {
      const int me = ++rec_->arrived;
      rec_->cv.notify_all();
      rec_->cv.wait_for(l, std::chrono::seconds(5), [&] { return rec_->arrived >= rec_->wave; });
      if (++rec_->left_wave == rec_->wave) rec_->wave_over = true;
      if (me > rec_->host_pending) {
        ++rec_->refused;
        return nullptr;
      }
    }
    if (rec_->lanes <= 0) return nullptr;
    --rec_->lanes;
    return std::make_unique<disk_remote>(root_, rec_, ++rec_->opened);
  }

 private:
  fs::path root_;
  std::shared_ptr<lane_record> rec_;
  int id_;
};

constexpr const char* kExtraRel = "gen/000001/extra.bin";

}  // namespace

TEST_CASE("sync: a big file comes over several lanes at once, and arrives whole", "[mobile-link]") {
  rig r(20 * 1024 * 1024);
  auto rec = std::make_shared<lane_record>();
  rec->lanes = 8;  // more than the copy asks for
  rec->gate_rel = kExtraRel;
  disk_remote remote(r.catalogue_home / ".mediaviewer", rec);
  auto cfg = r.sync_config();
  cfg.catalogue_root = "c2c2c2c2c2c2c2c2";
  auto plan = mob::check_catalogue(remote, cfg);
  REQUIRE(plan.outcome == mob::sync_outcome::copy_available);
  std::uint64_t last = 0;
  bool forward = true;
  REQUIRE(mob::copy_catalogue(remote, cfg, plan, [&](std::uint64_t done, std::uint64_t total) {
    forward = forward && done >= last && done <= total;
    last = done;
  }, nullptr) == mob::sync_outcome::installed);  // installed: every file matched its hash
  CHECK(rec->opened == cfg.lanes - 1);
  CHECK(rec->overlapped);
  CHECK(forward);
  CHECK(last == plan.total_bytes);
  const auto size = fs::file_size(r.catalogue_home / ".mediaviewer" / kExtraRel);
  CHECK(rec->handed_bytes(kExtraRel) == size);  // nothing handed over twice

  SECTION("one lane alone: no lanes are asked for, and one read brings the file") {
    auto one = std::make_shared<lane_record>();
    one->lanes = 8;
    disk_remote alone(r.catalogue_home / ".mediaviewer", one);
    auto single = r.sync_config();
    single.catalogue_root = "c2c2c2c2c2c2c2c2";
    single.library_dir = (r.dir.root / "phone-single").string();
    single.lanes = 1;
    auto p1 = mob::check_catalogue(alone, single);
    REQUIRE(mob::copy_catalogue(alone, single, p1, nullptr, nullptr) == mob::sync_outcome::installed);
    CHECK(one->opened == 0);
    CHECK(one->handed[kExtraRel].front().first == 0);
    CHECK(one->handed_bytes(kExtraRel) == size);
  }
}

// Blocks of 4 KB, random then zeros: deflate keeps about half of it.
static std::string half_compressible(std::size_t n) {
  std::string s(n, '\0');
  std::uint32_t x = 12345;
  for (std::size_t i = 0; i < n; ++i) {
    if ((i / 4096) % 2 == 0) {
      x = x * 1664525u + 1013904223u;
      s[i] = static_cast<char>(x >> 24);
    }
  }
  return s;
}

TEST_CASE("sync: a file with a compressed copy comes compressed, is inflated, and installs whole", "[mobile-link]") {
  rig r;
  r.pub.packed = true;
  r.pub.publish(2, half_compressible(20 * 1024 * 1024));  // compressed, still enough for lanes
  const fs::path nas = r.catalogue_home / ".mediaviewer";
  const std::string rel = "gen/000002/extra.bin";
  const std::string zrel = rel + catalog::kPackedSuffix;
  REQUIRE(fs::exists(nas / zrel));
  const auto size = fs::file_size(nas / rel);
  const auto zsize = fs::file_size(nas / zrel);
  CHECK(zsize < size * 6 / 10);
  auto rec = std::make_shared<lane_record>();
  rec->lanes = 8;
  disk_remote remote(nas, rec);
  auto cfg = r.sync_config();
  cfg.catalogue_root = "c2c2c2c2c2c2c2c2";
  auto plan = mob::check_catalogue(remote, cfg);
  REQUIRE(plan.outcome == mob::sync_outcome::copy_available);
  CHECK(plan.total_bytes < size);  // what crosses the link
  const fs::path library = cfg.library_dir;

  SECTION("the copy brings the compressed copy alone, over lanes, and the file installed is the file") {
    std::uint64_t last = 0;
    REQUIRE(mob::copy_catalogue(remote, cfg, plan, [&](std::uint64_t done, std::uint64_t) { last = done; }, nullptr) ==
            mob::sync_outcome::installed);
    CHECK(rec->handed_bytes(zrel) == zsize);
    CHECK(rec->handed_bytes(rel) == 0);
    CHECK(rec->opened > 0);  // the compressed copy, too, goes over several connections
    CHECK(last == plan.total_bytes);
    const auto installed = mob::read_installed(cfg.library_dir);
    REQUIRE(installed);
    const fs::path gen = library / "gen" / installed->dir;
    CHECK(read_all(gen / "extra.bin") == read_all(nas / rel));
    CHECK_FALSE(fs::exists(gen / "extra.bin.z.part"));
    CHECK_FALSE(fs::exists(gen / "extra.bin.part"));
  }

  SECTION("stopped part-way, the next run resumes the compressed copy where it stopped") {
    cfg.lanes = 1;
    mob::cancel_flag stop;
    CHECK(mob::copy_catalogue(remote, cfg, plan, [&](std::uint64_t done, std::uint64_t) {
      if (done > 1024 * 1024) stop.stop.store(true);
    }, &stop) == mob::sync_outcome::cancelled);
    auto again = mob::check_catalogue(remote, cfg);
    REQUIRE(again.outcome == mob::sync_outcome::copy_available);
    CHECK(again.total_bytes == plan.total_bytes);
    CHECK(again.done_bytes > 1024 * 1024 - 256 * 1024);
    rec->handed.clear();
    REQUIRE(mob::copy_catalogue(remote, cfg, again, nullptr, nullptr) == mob::sync_outcome::installed);
    CHECK(rec->first_offset(zrel) > 0);
    CHECK(rec->handed_bytes(zrel) < zsize);
    CHECK(read_all(library / "gen" / mob::read_installed(cfg.library_dir)->dir / "extra.bin") == read_all(nas / rel));
  }

  SECTION("a part copy of the file itself, from a phone before this, is resumed as it is") {
    const fs::path staging = library / "staging" / "1-2";
    fs::create_directories(staging);
    const std::string whole = read_all(nas / rel);
    write_file(staging / "extra.bin.part", whole.substr(0, 1024 * 1024));
    auto resumed = mob::check_catalogue(remote, cfg);
    REQUIRE(resumed.outcome == mob::sync_outcome::copy_available);
    CHECK(resumed.total_bytes > size);  // this file counts whole: it comes as itself
    REQUIRE(mob::copy_catalogue(remote, cfg, resumed, nullptr, nullptr) == mob::sync_outcome::installed);
    CHECK(rec->handed_bytes(zrel) == 0);
    CHECK(rec->handed_bytes(rel) == size - 1024 * 1024);
  }

  SECTION("a compressed copy that is not what the manifest signed is refused, and nothing installs") {
    std::string bad = read_all(nas / zrel);
    bad[bad.size() / 2] = static_cast<char>(bad[bad.size() / 2] ^ 0x55);
    write_file(nas / zrel, bad);
    CHECK(mob::copy_catalogue(remote, cfg, plan, nullptr, nullptr) == mob::sync_outcome::rejected);
    CHECK_FALSE(fs::exists(library / "installed.json"));
  }
}

TEST_CASE("sync: a lane a service from before turns away is tried again, so the copy has them all", "[mobile-link]") {
  // A service before 2026-11-28 takes 2 handshakes at once from one address; the copy opens 3
  // lanes together, and the third was lost for the whole copy.
  rig r(20 * 1024 * 1024);
  auto rec = std::make_shared<lane_record>();
  rec->lanes = 8;
  auto cfg = r.sync_config();
  cfg.catalogue_root = "c2c2c2c2c2c2c2c2";
  REQUIRE(cfg.lanes - 1 == 3);
  rec->wave = cfg.lanes - 1;
  rec->host_pending = 2;
  disk_remote remote(r.catalogue_home / ".mediaviewer", rec);
  auto plan = mob::check_catalogue(remote, cfg);
  REQUIRE(mob::copy_catalogue(remote, cfg, plan, nullptr, nullptr) == mob::sync_outcome::installed);
  CHECK(rec->refused == 1);
  CHECK(rec->opened == cfg.lanes - 1);
}

TEST_CASE("sync: a lane that drops mid-segment hands the rest of it to another", "[mobile-link]") {
  rig r(20 * 1024 * 1024);
  auto rec = std::make_shared<lane_record>();
  rec->lanes = 3;
  rec->gate_rel = kExtraRel;
  rec->drop_lane = 2;
  rec->drop_after = 512 * 1024;
  disk_remote remote(r.catalogue_home / ".mediaviewer", rec);
  auto cfg = r.sync_config();
  cfg.catalogue_root = "c2c2c2c2c2c2c2c2";
  auto plan = mob::check_catalogue(remote, cfg);
  REQUIRE(mob::copy_catalogue(remote, cfg, plan, nullptr, nullptr) == mob::sync_outcome::installed);
  CHECK(rec->dropped);
  // What the dropped lane had stayed: the segment's rest came from another, nothing twice.
  CHECK(rec->handed_bytes(kExtraRel) == fs::file_size(r.catalogue_home / ".mediaviewer" / kExtraRel));
}

TEST_CASE("sync: when every lane goes, the copy is unreachable, keeps its prefix, and the next run resumes", "[mobile-link]") {
  rig r(20 * 1024 * 1024);
  auto rec = std::make_shared<lane_record>();
  rec->lanes = 3;
  rec->gate_rel = kExtraRel;
  rec->drop_all = true;
  rec->drop_after = 768 * 1024;
  disk_remote remote(r.catalogue_home / ".mediaviewer", rec);
  auto cfg = r.sync_config();
  cfg.catalogue_root = "c2c2c2c2c2c2c2c2";
  auto plan = mob::check_catalogue(remote, cfg);
  CHECK(mob::copy_catalogue(remote, cfg, plan, nullptr, nullptr) == mob::sync_outcome::unreachable);
  CHECK(rec->opened == 3);
  CHECK_FALSE(fs::exists(fs::path(cfg.library_dir) / "installed.json"));
  const fs::path part = fs::path(cfg.library_dir) / "staging" / "1-1" / "extra.bin.part";
  const std::string held = read_all(part);
  const std::string whole = read_all(r.catalogue_home / ".mediaviewer" / kExtraRel);
  REQUIRE(held.size() > 0);
  CHECK(whole.compare(0, held.size(), held) == 0);

  rec->drop_all = false;
  rec->handed.clear();
  rec->lanes = 3;
  auto again = mob::check_catalogue(remote, cfg);
  REQUIRE(mob::copy_catalogue(remote, cfg, again, nullptr, nullptr) == mob::sync_outcome::installed);
  CHECK(rec->first_offset(kExtraRel) == held.size());
}

TEST_CASE("sync: a copy over lanes stopped part-way leaves a prefix, and resumes after it", "[mobile-link]") {
  rig r(20 * 1024 * 1024);
  auto rec = std::make_shared<lane_record>();
  rec->lanes = 3;
  rec->gate_rel = kExtraRel;
  disk_remote remote(r.catalogue_home / ".mediaviewer", rec);
  auto cfg = r.sync_config();
  cfg.catalogue_root = "c2c2c2c2c2c2c2c2";
  auto plan = mob::check_catalogue(remote, cfg);
  mob::cancel_flag stop;
  const fs::path source = r.catalogue_home / ".mediaviewer" / kExtraRel;
  const fs::path part = fs::path(cfg.library_dir) / "staging" / "1-1" / "extra.bin.part";
  // The file's first segment comes; every later one waits until the stop. Stopped by bytes
  // arrived instead, lanes bringing segments out of order and far ahead left a prefix of
  // nothing, or the whole file, now and then.
  rec->hold_from = 2 * 1024 * 1024;  // sync.cpp kSegmentBytes
  CHECK(mob::copy_catalogue(remote, cfg, plan, [&](std::uint64_t, std::uint64_t) {
    std::error_code ec;
    if (fs::file_size(part, ec) > 0 && !ec && !stop.stopped()) {
      stop.stop.store(true);
      std::lock_guard l(rec->m);
      rec->released = true;
      rec->cv.notify_all();
    }
  }, &stop) == mob::sync_outcome::cancelled);
  CHECK(rec->overlapped);
  REQUIRE(fs::exists(part));
  const std::string held = read_all(part);
  const std::string whole = read_all(source);
  REQUIRE(held.size() > 0);
  REQUIRE(held.size() < whole.size());
  CHECK(whole.compare(0, held.size(), held) == 0);  // the start of the file, and only that

  auto again = mob::check_catalogue(remote, cfg);
  REQUIRE(again.outcome == mob::sync_outcome::copy_available);
  CHECK(again.done_bytes >= held.size());
  rec->handed.clear();
  rec->lanes = 3;
  rec->hold_from = UINT64_MAX;
  REQUIRE(mob::copy_catalogue(remote, cfg, again, nullptr, nullptr) == mob::sync_outcome::installed);
  CHECK(rec->first_offset(kExtraRel) == held.size());  // nothing on the phone asked for again
  CHECK(rec->handed_bytes(kExtraRel) == whole.size() - held.size());
}

TEST_CASE("sync: a generation published mid-copy keeps what is the same, fetches the rest, and installs the new set",
          "[mobile-link]") {
  rig r;
  auto rec = std::make_shared<lane_record>();
  disk_remote remote(r.catalogue_home / ".mediaviewer", rec);
  auto cfg = r.sync_config();
  cfg.catalogue_root = "c2c2c2c2c2c2c2c2";
  const fs::path library = cfg.library_dir;
  const std::uint64_t mb = 1024 * 1024;
  // Two files no generation changes, and the rows: three photos, then one deleted on the server.
  r.pub.gen_files = {{"same_a.bin", std::string(3 * mb, 'a')}, {"same_b.bin", std::string(3 * mb, 'b')}};
  r.pub.assets = 3;
  r.pub.publish(2);

  // A slow link: the copy of generation 2 is cut short inside same_b.bin.
  auto plan = mob::check_catalogue(remote, cfg);
  REQUIRE(plan.outcome == mob::sync_outcome::copy_available);
  REQUIRE(plan.generation == 2);
  mob::cancel_flag stop;
  const std::uint64_t cut = plan.total_bytes - 2 * mb;
  CHECK(mob::copy_catalogue(remote, cfg, plan, [&](std::uint64_t done, std::uint64_t) {
    if (done > cut) stop.stop.store(true);
  }, &stop) == mob::sync_outcome::cancelled);
  const fs::path part = library / "staging" / "1-2" / "same_b.bin.part";
  REQUIRE(fs::exists(library / "staging" / "1-2" / "same_a.bin"));
  REQUIRE(fs::exists(part));
  const std::uint64_t held = fs::file_size(part);
  REQUIRE(held > 0);
  REQUIRE(held < 3 * mb);

  // Meanwhile the server deletes a photo and publishes generation 3.
  r.pub.assets = 2;
  r.pub.publish(3);
  auto next = mob::check_catalogue(remote, cfg);
  REQUIRE(next.outcome == mob::sync_outcome::copy_available);
  REQUIRE(next.generation == 3);
  CHECK(next.done_bytes >= 3 * mb + held);  // what the cut copy holds of it counts
  CHECK(fs::exists(part));  // a check, which runs beside a copy, moves nothing
  rec->handed.clear();
  REQUIRE(mob::copy_catalogue(remote, cfg, next, nullptr, nullptr) == mob::sync_outcome::installed);
  CHECK(rec->handed_bytes("gen/000003/same_a.bin") == 0);  // kept whole
  CHECK(rec->first_offset("gen/000003/same_b.bin") == held);  // resumed where it stopped
  CHECK(rec->handed_bytes("gen/000003/same_b.bin") == 3 * mb - held);
  CHECK(rec->handed_bytes("gen/000003/catalog.db") == fs::file_size(r.catalogue_home / ".mediaviewer" / "gen/000003/catalog.db"));
  const auto installed = mob::read_installed(cfg.library_dir);
  REQUIRE(installed);
  CHECK(installed->generation == 3);
  CHECK_FALSE(fs::exists(library / "staging" / "1-2"));
  CHECK_FALSE(fs::exists(library / "gen" / installed->dir / "plan.json"));

  // The phone shows the new set: the deleted photo is not in it.
  const auto ids = [&] {
    std::vector<std::int64_t> out;
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open_v2((library / "gen" / installed->dir / "catalog.db").c_str(), &db, SQLITE_OPEN_READONLY, nullptr) ==
            SQLITE_OK);
    sqlite3_stmt* q = nullptr;
    REQUIRE(sqlite3_prepare_v2(db, "SELECT id FROM assets ORDER BY id", -1, &q, nullptr) == SQLITE_OK);
    while (sqlite3_step(q) == SQLITE_ROW) out.push_back(sqlite3_column_int64(q, 0));
    sqlite3_finalize(q);
    sqlite3_close(db);
    return out;
  }();
  CHECK(ids == std::vector<std::int64_t>{1, 2});

  SECTION("the next generation takes what it shares from the installed one") {
    r.pub.publish(4);
    auto fourth = mob::check_catalogue(remote, cfg);
    REQUIRE(fourth.generation == 4);
    rec->handed.clear();
    REQUIRE(mob::copy_catalogue(remote, cfg, fourth, nullptr, nullptr) == mob::sync_outcome::installed);
    CHECK(rec->handed_bytes("gen/000004/same_a.bin") == 0);
    CHECK(rec->handed_bytes("gen/000004/same_b.bin") == 0);
    CHECK(rec->handed_bytes("gen/000004/extra.bin") > 0);  // changed: brought
    CHECK(mob::read_installed(cfg.library_dir)->generation == 4);
  }
  SECTION("a file the manifest names with another hash is fetched, never taken from the phone") {
    r.pub.gen_files[0].second = std::string(3 * mb, 'c');  // same name and size, other bytes
    r.pub.publish(4);
    auto fourth = mob::check_catalogue(remote, cfg);
    rec->handed.clear();
    REQUIRE(mob::copy_catalogue(remote, cfg, fourth, nullptr, nullptr) == mob::sync_outcome::installed);
    CHECK(rec->handed_bytes("gen/000004/same_a.bin") == 3 * mb);
    CHECK(read_all(library / "gen" / mob::read_installed(cfg.library_dir)->dir / "same_a.bin") == std::string(3 * mb, 'c'));
  }
}

namespace {
struct fake_packs final : mob::remote_file {
  std::atomic<int> reads{0};
  int at_gate = 0, most_at_gate = 0;  // under m
  std::string pack = std::string(1 << 20, 'a');
  std::mutex m;
  std::condition_variable cv;
  bool gate_open = true;
  mv::result<std::vector<serve::root_info>> roots() override { return std::vector<serve::root_info>{}; }
  mv::result<std::vector<serve::list_entry>> list(const std::string&, const std::string&) override { return std::vector<serve::list_entry>{}; }
  mv::result<serve::stat_info> stat(const std::string&, const std::string&) override { return serve::stat_info{}; }
  mv::expected read_range(const std::string&, const std::string&, std::uint64_t at, std::uint64_t length,
                          const mob::byte_sink& sink, const mob::cancel_flag*, bool) override {
    {
      std::unique_lock lock(m);
      most_at_gate = std::max(most_at_gate, ++at_gate);
      cv.notify_all();
      cv.wait(lock, [this] { return gate_open; });
      --at_gate;
    }
    reads.fetch_add(1);
    (void)sink(at, std::span(reinterpret_cast<const std::uint8_t*>(pack.data()) + at, length));
    return {};
  }
};
}  // namespace

TEST_CASE("thumb cache: neighbours merge into one read; a disk hit needs no network; LRU stays under its budget", "[mobile-link]") {
  scratch d;
  fake_packs remote;
  remote.gate_open = false;
  mob::thumb_cache cache((d.root / "thumbs").string(), 1 << 20, remote);

  const auto want = [&](std::uint64_t at, std::uint32_t len) {
    catalog::thumb_location w;
    w.pack = "t-000.pack";
    w.offset = at;
    w.length = len;
    return w;
  };
  std::mutex done_m;
  std::condition_variable done_cv;
  int done_count = 0;
  const auto record = [&](mv::result<std::vector<std::uint8_t>> r) {
    REQUIRE(r);
    std::lock_guard lock(done_m);
    ++done_count;
    done_cv.notify_all();
  };
  // Queued together before any worker may read (no catalogue root yet), so they merge into one.
  auto a = cache.request(want(0, 1000), 0, record);
  auto b = cache.request(want(1000, 1000), 0, record);
  auto c = cache.request(want(5000, 1000), 0, record);
  cache.set_catalogue_root("root");
  {
    std::lock_guard lock(remote.m);
    remote.gate_open = true;
  }
  remote.cv.notify_all();
  {
    std::unique_lock lock(done_m);
    REQUIRE(done_cv.wait_for(lock, std::chrono::seconds(5), [&] { return done_count == 3; }));
  }
  CHECK(remote.reads.load() == 1);
  const int reads_before = remote.reads.load();

  // On disk now: no network.
  auto again = cache.request(want(0, 1000), 0, record);
  CHECK(remote.reads.load() == reads_before);

  // A request cancelled while it waits hears so, once.
  {
    std::lock_guard lock(remote.m);
    remote.gate_open = false;
  }
  std::atomic<int> told{0};
  std::atomic<bool> cancelled{false};
  // kWorkers in flight (far apart: none merge) hold every worker at the gate; one more waits in
  // the queue and is cancelled. Tiles apart are read at once, not two at a time as before.
  for (int i = 0; i < mob::thumb_cache::kWorkers; ++i) {
    (void)cache.request(want(800000 + static_cast<std::uint64_t>(i) * 40000, 1000), 0, [](auto) {});
  }
  {
    std::unique_lock lock(remote.m);
    REQUIRE(remote.cv.wait_for(lock, std::chrono::seconds(5),
                               [&] { return remote.at_gate == mob::thumb_cache::kWorkers; }));
  }
  CHECK(mob::thumb_cache::kWorkers > 2);
  auto waiting = cache.request(want(700000, 1000), 1, [&](mv::result<std::vector<std::uint8_t>> r) {
    ++told;
    cancelled = !r && r.error() == mv::status::cancelled;
  });
  waiting->stop.store(true);
  {
    std::lock_guard lock(remote.m);
    remote.gate_open = true;
  }
  remote.cv.notify_all();
  for (int i = 0; i < 200 && told.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(told.load() == 1);
  CHECK(cancelled.load());
  // A want that could never be a tile fails alone.
  catalog::thumb_location bad = want(0, 1000);
  bad.pack = "../etc";
  bool refused = false;
  (void)cache.request(bad, 0, [&](mv::result<std::vector<std::uint8_t>> r) { refused = !r; });
  CHECK(refused);

  // Under its budget however much arrives.
  for (int i = 0; i < 400; ++i) {
    (void)cache.request(want(20000 + static_cast<std::uint64_t>(i) * 2000, 2000), 1, [](auto) {});
  }
  for (int i = 0; i < 200 && cache.bytes_used() < 256 * 1024; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(cache.bytes_used() <= (1 << 20));
}

// ---- the sample library (docs/plans/mobile.md §11.1): a static folder, the same sync ----------

TEST_CASE("sample: LOCKED is the same library with its owner's lock, with no service", "[mobile-link]") {
  CHECK(mob::sample::is_locked_code("LOCKED"));
  CHECK(mob::sample::is_locked_code(" locked\n"));
  CHECK(mob::sample::is_locked_code("mediaviewer://sample-locked"));
  CHECK(mob::sample::is_locked_code("MediaViewer://Sample-Locked/"));
  CHECK_FALSE(mob::sample::is_locked_code("SAMPLE"));
  CHECK_FALSE(mob::sample::is_locked_code("GUEST"));
  CHECK_FALSE(mob::sample::is_code("LOCKED"));
  CHECK_FALSE(mob::sample::is_guest_code("LOCKED"));
  const auto locked = mob::sample::payload(false, true);
  const auto plain = mob::sample::payload();
  CHECK(locked.lock_required);
  CHECK_FALSE(plain.lock_required);
  CHECK(locked.grant_for_s == 0);
  // The same signed library: the same id, key and check code; only the lock differs.
  CHECK(locked.library_id == plain.library_id);
  CHECK(locked.publisher_key == plain.publisher_key);
  CHECK(locked.fingerprint == plain.fingerprint);
  mv_pair_info info{};
  REQUIRE(mv_pair_parse("LOCKED", 0, &info) == MV_LINK_OK);
  CHECK(info.sample == 1);
  CHECK(info.lock_required == 1);
  CHECK(info.lock_pin == 1);
  CHECK(info.grant_for_s == 0);
  mv_pair_info sample{};
  REQUIRE(mv_pair_parse("SAMPLE", 0, &sample) == MV_LINK_OK);
  CHECK(sample.lock_required == 0);
  // Its PIN, the one a host would set: the same verifier on every device, and 123456 opens it.
  char verifier[300] = {};
  const int32_t n = mv_sample_lock_pin(verifier, sizeof verifier);
  REQUIRE(n > 0);
  CHECK(std::string(verifier) == mob::sample::lock_pin_verifier());
  CHECK(mv_lock_pin_check(verifier, "123456") == 1);
  CHECK(mv_lock_pin_check(verifier, "654321") == 0);
  char small[8] = {};
  CHECK(mv_sample_lock_pin(small, sizeof small) == -2);
}

TEST_CASE("sample: GUEST is the same library as a ten-minute guest, with no service", "[mobile-link]") {
  CHECK(mob::sample::is_guest_code("GUEST"));
  CHECK(mob::sample::is_guest_code(" guest\n"));
  CHECK(mob::sample::is_guest_code("mediaviewer://sample-guest"));
  CHECK(mob::sample::is_guest_code("MediaViewer://Sample-Guest/"));
  CHECK_FALSE(mob::sample::is_guest_code("SAMPLE"));
  CHECK_FALSE(mob::sample::is_guest_code("GUESTS"));
  CHECK_FALSE(mob::sample::is_code("GUEST"));
  const auto guest = mob::sample::payload(true);
  const auto plain = mob::sample::payload();
  CHECK(guest.grant_for_s == mob::sample::kGuestSeconds);
  CHECK(plain.grant_for_s == 0);
  // The same signed library: the same id, key and check code; only the grant differs.
  CHECK(guest.library_id == plain.library_id);
  CHECK(guest.publisher_key == plain.publisher_key);
  CHECK(guest.fingerprint == plain.fingerprint);
  // Through the C ABI, as the app reads it.
  mv_pair_info info{};
  REQUIRE(mv_pair_parse("GUEST", 0, &info) == MV_LINK_OK);
  CHECK(info.sample == 1);
  CHECK(info.grant_for_s == mob::sample::kGuestSeconds);
  REQUIRE(mv_pair_parse("SAMPLE", 0, &info) == MV_LINK_OK);
  CHECK(info.grant_for_s == 0);
}

TEST_CASE("sample: one fixed code and its link, nothing else", "[mobile-link]") {
  CHECK(mob::sample::is_code("SAMPLE"));
  CHECK(mob::sample::is_code("  sample\n"));
  CHECK(mob::sample::is_code("Sample"));
  CHECK(mob::sample::is_code("mediaviewer://sample"));
  CHECK(mob::sample::is_code("MediaViewer://Sample/"));
  CHECK_FALSE(mob::sample::is_code(""));
  CHECK_FALSE(mob::sample::is_code("SAMPLES"));
  CHECK_FALSE(mob::sample::is_code("sam ple"));
  CHECK_FALSE(mob::sample::is_code("mediaviewer://sample/x"));
  CHECK_FALSE(mob::sample::is_code("mediaviewer://pair#sample"));

  const auto p = mob::sample::payload();
  CHECK(catalog::to_hex(p.publisher_key) == mob::sample::kPublisherKey);  // the constant decodes
  CHECK(p.library_id == mob::sample::kLibraryID);
  CHECK(p.fingerprint.size() >= 8);
  CHECK(mob::sample::kBase.substr(0, 8) == "https://");
  CHECK(mob::sample::kBase.back() == '/');

  mv_pair_info info{};
  REQUIRE(mv_pair_parse("sample", 1, &info) == MV_LINK_OK);
  CHECK(info.sample == 1);
  CHECK(std::string(info.library_name) == "Sample library");
  CHECK(std::string(info.fingerprint) == p.fingerprint);
  CHECK(std::string(info.local).empty());
  CHECK(std::string(info.public_name).empty());
  // It never expires, and nothing is redeemed.
  REQUIRE(mv_pair_parse("mediaviewer://sample", INT64_MAX, &info) == MV_LINK_OK);
  const key32 device = random_key();
  CHECK(mv_pair_redeem(&info, device.data(), "iPhone", nullptr, nullptr) == MV_LINK_OK);
  // A wrong code is what it always was.
  CHECK(mv_pair_parse("SAMPLE-1", 1, &info) == MV_LINK_INVALID);
  CHECK(mv_pair_parse("hello", 1, &info) == MV_LINK_INVALID);
  CHECK(std::string(mv_sample_base()) == mob::sample::kBase);
}

TEST_CASE("sample: a path maps to one flat file name, or to none", "[mobile-link]") {
  using mob::sample::flat_name;
  CHECK(flat_name("c0c0c0c0c0c0c0c0", "current.json") == "c0c0c0c0c0c0c0c0__current.json");
  CHECK(flat_name("c0c0c0c0c0c0c0c0", "gen/000001/catalog.db") == "c0c0c0c0c0c0c0c0__gen__000001__catalog.db");
  CHECK(flat_name("a0a0a0a0a0a0a0a0", "Sample library/Dogs/dog-01.jpg") ==
        "a0a0a0a0a0a0a0a0__Sample_library__Dogs__dog-01.jpg");
  CHECK_FALSE(flat_name("c0c0c0c0c0c0c0c0", ""));
  CHECK_FALSE(flat_name("", "current.json"));
  CHECK_FALSE(flat_name("c0/c0", "current.json"));
  CHECK_FALSE(flat_name("c0c0c0c0c0c0c0c0", "../current.json"));
  CHECK_FALSE(flat_name("c0c0c0c0c0c0c0c0", "gen/./x"));
  CHECK_FALSE(flat_name("c0c0c0c0c0c0c0c0", "/current.json"));
  CHECK_FALSE(flat_name("c0c0c0c0c0c0c0c0", "gen//x"));
  CHECK_FALSE(flat_name("c0c0c0c0c0c0c0c0", "a\\b"));
  CHECK_FALSE(flat_name("c0c0c0c0c0c0c0c0", "caf\xc3\xa9.jpg"));
  CHECK_FALSE(flat_name("c0c0c0c0c0c0c0c0", "a?b"));
}

namespace {

constexpr const char* kSampleCatalogueRoot = "c0c0c0c0c0c0c0c0";
constexpr const char* kSampleMediaRoot = "a0a0a0a0a0a0a0a0";
constexpr const char* kTestBase = "https://static.example.test/sample/";
constexpr const char* kTestPack = "t-0123456789abcdef0123456789abcdef.pack";

// What tools/ios/sample-library.sh uploads, made from a publisher's destination and its photos:
// the flat files, and files.json signed by the publisher's key for everything sync does not check.
struct static_folder {
  fs::path dir;
  // Fetched from several threads at once (different files hold different locks).
  std::atomic<int> fetches{0};
  std::atomic<bool> down{false};
  std::mutex asked_m;
  std::vector<std::string> asked;      // under asked_m
  std::atomic<std::uint64_t> served{0};  // bytes handed to sinks, all fetches
  std::atomic<mob::cancel_flag*> trip{nullptr};  // fired once `served` reaches `trip_at`
  std::atomic<std::uint64_t> trip_at{0};

  std::vector<std::string> asked_now() {
    std::lock_guard lock(asked_m);
    return asked;
  }

  void fill(const fs::path& catalogue, const fs::path& photos, const std::string& share, const std::string& library_id,
            const std::vector<std::uint8_t>& secret) {
    fs::create_directories(dir);
    std::string files;
    const auto add = [&](const char* root, const fs::path& from) {
      for (const auto& e : fs::recursive_directory_iterator(from)) {
        if (!e.is_regular_file()) continue;
        const std::string rel = fs::relative(e.path(), from).generic_string();
        const auto name = mob::sample::flat_name(root, rel);
        REQUIRE(name);
        fs::copy_file(e.path(), dir / *name, fs::copy_options::overwrite_existing);
        const bool by_sync = std::string(root) == kSampleCatalogueRoot &&
                             (rel == "current.json" || rel.rfind("gen/", 0) == 0 || rel.rfind("models/", 0) == 0);
        if (by_sync) continue;
        const std::string bytes = read_all(e.path());
        if (!files.empty()) files += ",";
        files += "{\"name\":\"" + *name + "\",\"size\":" + std::to_string(bytes.size()) + ",\"sha256\":\"" +
                 sha256_hex(bytes) + "\"}";
      }
    };
    add(kSampleCatalogueRoot, catalogue);
    add(kSampleMediaRoot, photos);
    const std::string list = std::string("{\"format\":1,\"library_id\":\"") + library_id + "\",\"roots\":[{\"id\":\"" +
                             kSampleCatalogueRoot + "\",\"label\":\"Catalogue\"},{\"id\":\"" + kSampleMediaRoot +
                             "\",\"label\":\"" + share + "\"}],\"files\":[" + files + "]}";
    std::string msg(mob::sample::kFilesContext);
    msg += list;
    unsigned char sig[crypto_sign_BYTES];
    crypto_sign_detached(sig, nullptr, reinterpret_cast<const unsigned char*>(msg.data()), msg.size(), secret.data());
    std::string escaped;  // the list as a JSON string: it holds quotes, nothing else to escape
    for (char c : list) {
      if (c == '"' || c == '\\') escaped += '\\';
      escaped += c;
    }
    write_file(dir / "files.json", "{\"signature\":\"" + catalog::to_hex(std::span<const std::uint8_t>(sig, sizeof sig)) +
                                       "\",\"list\":\"" + escaped + "\"}");
  }

  // The host's GET: ranges (offsets from `at`), a 404 for what is not there, and the network gone when `down`.
  static int32_t fetch(void* ctx, const char* url, uint64_t at, uint64_t length, mv_sink_fn sink, void* sink_ctx,
                       mv_stopped_fn stopped, void* stopped_ctx) {
    auto* self = static_cast<static_folder*>(ctx);
    ++self->fetches;
    const std::string u(url);
    {
      std::lock_guard lock(self->asked_m);
      self->asked.push_back(u);
    }
    if (self->down) return MV_LINK_UNREACHABLE;
    if (u.rfind(kTestBase, 0) != 0) return MV_LINK_NOT_FOUND;
    std::ifstream f(self->dir / u.substr(std::strlen(kTestBase)), std::ios::binary);
    if (!f) return MV_LINK_NOT_FOUND;
    f.seekg(0, std::ios::end);
    const auto size = static_cast<std::uint64_t>(f.tellg());
    const std::uint64_t end = length == UINT64_MAX || at + length > size ? size : at + length;
    std::vector<char> buf(64 * 1024);
    for (std::uint64_t pos = at; pos < end;) {
      if (stopped(stopped_ctx)) return MV_LINK_CANCELLED;
      const std::uint64_t n = std::min<std::uint64_t>(buf.size(), end - pos);
      f.seekg(static_cast<std::streamoff>(pos));
      f.read(buf.data(), static_cast<std::streamsize>(n));
      if (sink(sink_ctx, pos - at, reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(n)) == 0) {
        return MV_LINK_CANCELLED;
      }
      const std::uint64_t now = self->served += n;
      if (auto* t = self->trip.load(); t && now >= self->trip_at) t->stop = true;
      pos += n;
    }
    return MV_LINK_OK;
  }

  mob::sample::fetch_fn as_fetch() {
    return [this](const std::string& url, std::uint64_t at, std::uint64_t length, const mob::byte_sink& sink,
                  const std::function<bool()>&) -> mv::expected {
      struct k { const mob::byte_sink* s; } c{&sink};
      const int32_t r = fetch(this, url.c_str(), at, length,
                              [](void* p, uint64_t o, const uint8_t* d, size_t n) -> int32_t {
                                return (*static_cast<k*>(p)->s)(o, std::span<const std::uint8_t>(d, n)) ? 1 : 0;
                              },
                              &c, [](void*) -> int32_t { return 0; }, nullptr);
      if (r == MV_LINK_OK) return {};
      if (r == MV_LINK_CANCELLED) return mv::err(mv::status::cancelled);
      return mv::err(r == MV_LINK_NOT_FOUND ? mv::status::not_found : mv::status::io);
    };
  }
};

mv_mobile_link* open_static(const mob::sync_config& cfg, const std::string& cache, static_folder& folder,
                            const char* base = kTestBase) {
  mv_link_config c{};
  c.library_dir = cfg.library_dir.c_str();
  c.cache_dir = cache.c_str();
  c.library_id = cfg.library_id.c_str();
  c.publisher_key = cfg.publisher_key.data();
  c.static_base = base;
  c.fetch = &static_folder::fetch;
  c.fetch_ctx = &folder;
  return mv_link_open(&c);
}

// One sample folder from a real deliver(): a photo, a JPEG-512 pack, a 2 MB extra file to copy.
struct sample_rig {
  scratch dir;
  fs::path photos = dir.root / "photos";
  publisher pub{dir.root / "nas", dir.root / "work"};
  static_folder folder;
  mob::sync_config cfg;
  std::string cache = (dir.root / "thumbs").string();
  std::string pack_bytes;

  sample_rig() {
    REQUIRE(sodium_init() >= 0);
    write_file(photos / "2024" / "pic.bin", std::string(70000, 'p'));
    for (int i = 0; i < 4000; ++i) pack_bytes += static_cast<char>('a' + i % 26);
    // thumbs.idx: asset 1's JPEG-512 is 200 bytes at 1000 in the pack (catalog.cpp's layout).
    std::string idx = "MVTIDX01";
    const auto put = [&idx](std::uint64_t v, int bytes) {
      for (int b = 0; b < bytes; ++b) idx += static_cast<char>(v >> (8 * b) & 0xff);
    };
    put(1, 4);  // packs
    put(1, 4);  // rows
    std::string name(kTestPack);
    name.resize(40, '\0');
    idx += name;
    put(1, 8);     // asset
    put(0, 4);     // pack
    put(200, 4);   // length
    put(1000, 8);  // offset
    pub.gen_files.emplace_back("thumbs.idx", idx);
    std::string big(8 * 1024 * 1024, '\0');
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>(i * 7 % 251);
    write_file(photos / "2024" / "clip.bin", big);
    pub.publish(1, std::string(2 * 1024 * 1024, 'x'));
    write_file(dir.root / "nas" / ".mediaviewer" / "thumbs" / kTestPack, pack_bytes);
    folder.dir = dir.root / "static";
    folder.fill(dir.root / "nas" / ".mediaviewer", photos, "Photos", pub.library_id, pub.secret);
    cfg.library_dir = (dir.root / "phone").string();
    cfg.library_id = pub.library_id;
    std::copy(pub.pub.begin(), pub.pub.end(), cfg.publisher_key.begin());
  }

  // A file in the static folder, by its path under the publisher's destination or the photos.
  fs::path flat(const char* root, const std::string& rel) { return folder.dir / *mob::sample::flat_name(root, rel); }

  mob::sample::static_remote remote(std::uint64_t budget = mob::sample::static_remote::kVerifiedBudget) {
    return mob::sample::static_remote(kTestBase, folder.as_fetch(), cfg.publisher_key, cfg.library_id,
                                      (dir.root / "verified").string(), budget);
  }
};

const mv_sink_fn collect = [](void* ctx, uint64_t, const uint8_t* data, size_t size) -> int32_t {
  static_cast<std::string*>(ctx)->append(reinterpret_cast<const char*>(data), size);
  return 1;
};

}  // namespace

TEST_CASE("sample: a static folder installs through the same sync, and serves originals", "[mobile-link]") {
  sample_rig r;
  std::string got;

  SECTION("connect, check, copy, install, then an original by range") {
    mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder);
    REQUIRE(l);
    mv_route_report report{};
    REQUIRE(mv_link_connect(l, nullptr, &report) == MV_LINK_OK);
    CHECK(std::string(report.address) == "static.example.test");
    CHECK(report.over_internet == 1);
    CHECK(mv_link_is_connected(l) == 1);
    mv_sync_report check{};
    CHECK(mv_sync_check(l, &check) == MV_LINK_COPY_AVAILABLE);
    CHECK(check.generation == 1);
    mv_sync_report sync{};
    REQUIRE(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_OK);
    const auto installed = mob::read_installed(r.cfg.library_dir);
    REQUIRE(installed);
    CHECK(installed->generation == 1);
    CHECK(installed->catalogue_root == kSampleCatalogueRoot);
    CHECK(mv_sync_check(l, &check) == MV_LINK_UP_TO_DATE);
    // The sample's one offline folder, for the phone's "Not connected" (self-hosted.md §6).
    std::vector<std::pair<std::string, std::string>> offline;
    REQUIRE(mv_files_offline_roots(l, [](void* ctx, const char* id, const char* label, int32_t is_offline) {
              CHECK(is_offline == 1);
              static_cast<std::vector<std::pair<std::string, std::string>>*>(ctx)->emplace_back(id, label);
            }, &offline) == MV_LINK_OK);
    REQUIRE(offline.size() == 1);
    CHECK(offline[0].first == mob::sample::kOfflineRootID);
    CHECK(offline[0].second == "Travel drive");
    mv_catalogue_info info{};
    REQUIRE(mv_catalogue_read(l, &info) == MV_LINK_OK);
    CHECK(info.present == 1);
    CHECK(mv_asset_folder_check(l, 1) == MV_LINK_OK);
    CHECK(mv_file_read(l, 1, 0, UINT64_MAX, 0, nullptr, collect, &got) == MV_LINK_OK);
    CHECK(got == std::string(70000, 'p'));
    got.clear();
    CHECK(mv_file_read(l, 1, 100, 10, 0, nullptr, collect, &got) == MV_LINK_OK);
    CHECK(got == std::string(10, 'p'));
    // Every request stayed inside the folder it was given.
    for (const auto& u : r.folder.asked_now()) CHECK(u.rfind(kTestBase, 0) == 0);

    // Forget: reads stop and nothing connects again.
    mv_link_shut_down(l);
    got.clear();
    CHECK(mv_file_read(l, 1, 0, UINT64_MAX, 0, nullptr, collect, &got) != MV_LINK_OK);
    CHECK(mv_link_connect(l, nullptr, &report) == MV_LINK_UNREACHABLE);
    mv_link_close(l);
    mv_library_remove(r.cfg.library_dir.c_str());
    CHECK_FALSE(mob::read_installed(r.cfg.library_dir));
  }
  SECTION("a copy stopped part way resumes from where it got to, and installs") {
    mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder);
    REQUIRE(l);
    int asks = 0;
    const mv_sync_allowed_fn allowed = [](void* ctx) -> int32_t { return ++*static_cast<int*>(ctx) < 6 ? 1 : 0; };
    mv_sync_report first{};
    CHECK(mv_sync_copy(l, nullptr, allowed, nullptr, &asks, &first) == MV_LINK_WAITING);
    CHECK_FALSE(mob::read_installed(r.cfg.library_dir));
    mv_sync_report check{};
    REQUIRE(mv_sync_check(l, &check) == MV_LINK_COPY_AVAILABLE);
    CHECK(check.done_bytes > 0);  // what the stopped copy already holds
    CHECK(check.done_bytes < check.total_bytes);
    mv_sync_report second{};
    REQUIRE(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &second) == MV_LINK_OK);
    const auto installed = mob::read_installed(r.cfg.library_dir);
    REQUIRE(installed);
    CHECK(installed->generation == 1);
    mv_link_close(l);
  }
  SECTION("a catalogue the pinned key did not sign is refused, and nothing is installed") {
    const auto other = catalog::make_keypair();
    r.pub.publish(2, std::string(300000, 'y'), &other.second);
    r.folder.fill(r.dir.root / "nas" / ".mediaviewer", r.photos, "Photos", r.pub.library_id, r.pub.secret);
    mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder);
    REQUIRE(l);
    mv_route_report report{};
    REQUIRE(mv_link_connect(l, nullptr, &report) == MV_LINK_OK);
    mv_sync_report sync{};
    CHECK(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_REJECTED);
    CHECK_FALSE(mob::read_installed(r.cfg.library_dir));
    mv_link_close(l);
  }
  SECTION("a changed catalogue file is refused by its hash") {
    write_file(r.flat(kSampleCatalogueRoot, "gen/000001/extra.bin"), std::string(2 * 1024 * 1024 + 1, 'z'));
    mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder);
    REQUIRE(l);
    mv_sync_report sync{};
    CHECK(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_REJECTED);
    CHECK_FALSE(mob::read_installed(r.cfg.library_dir));
    mv_link_close(l);
  }
  SECTION("a list not signed by the pinned key: rejected, as a bad catalogue is, and nothing is read") {
    const auto other = catalog::make_keypair();
    r.folder.fill(r.dir.root / "nas" / ".mediaviewer", r.photos, "Photos", r.pub.library_id, other.second);
    mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder);
    REQUIRE(l);
    mv_route_report report{};
    CHECK(mv_link_connect(l, nullptr, &report) == MV_LINK_REJECTED);
    mv_sync_report check{};
    CHECK(mv_sync_check(l, &check) == MV_LINK_REJECTED);
    mv_sync_report sync{};
    CHECK(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_REJECTED);
    CHECK(sync.outcome == MV_LINK_REJECTED);
    CHECK_FALSE(mob::read_installed(r.cfg.library_dir));
    mv_link_close(l);
  }
  SECTION("no network: unreachable, named by its host") {
    r.folder.down = true;
    mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder);
    REQUIRE(l);
    mv_route_report report{};
    CHECK(mv_link_connect(l, nullptr, &report) == MV_LINK_UNREACHABLE);
    REQUIRE(report.failure_count == 1);
    CHECK(std::string(report.failures[0].address) == "static.example.test");
    mv_sync_report sync{};
    CHECK(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_UNREACHABLE);
    mv_link_close(l);
  }
  SECTION("a folder with no catalogue in it: unreachable, not installed") {
    mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder, "https://static.example.test/elsewhere/");
    REQUIRE(l);
    mv_route_report report{};
    CHECK(mv_link_connect(l, nullptr, &report) == MV_LINK_UNREACHABLE);
    mv_sync_report sync{};
    CHECK(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) != MV_LINK_OK);
    CHECK_FALSE(mob::read_installed(r.cfg.library_dir));
    mv_link_close(l);
  }
}

TEST_CASE("sample: a read from the middle of a file hands over file offsets", "[mobile-link]") {
  sample_rig r;
  auto remote = r.remote();
  std::vector<std::uint64_t> offsets;
  std::string got;
  const mob::byte_sink keep = [&](std::uint64_t offset, std::span<const std::uint8_t> b) {
    offsets.push_back(offset);
    got.append(reinterpret_cast<const char*>(b.data()), b.size());
    return true;
  };
  // A file sync checks (passed through by range) and a listed one (from its verified copy).
  REQUIRE(remote.read_range(kSampleCatalogueRoot, "gen/000001/extra.bin", 4096, 100, keep, nullptr, false));
  REQUIRE_FALSE(offsets.empty());
  CHECK(offsets.front() == 4096);
  CHECK(got == std::string(100, 'x'));
  offsets.clear();
  got.clear();
  REQUIRE(remote.read_range(kSampleMediaRoot, "2024/pic.bin", 4096, 100, keep, nullptr, false));
  REQUIRE_FALSE(offsets.empty());
  CHECK(offsets.front() == 4096);
  CHECK(got == std::string(100, 'p'));
}

TEST_CASE("sample: a JPEG-512 batch from the middle of a pack arrives", "[mobile-link]") {
  sample_rig r;
  auto remote = r.remote();
  mob::thumb_cache thumbs((r.dir.root / "tiles").string(), 1 << 20, remote);
  thumbs.set_catalogue_root(kSampleCatalogueRoot);
  std::promise<mv::result<std::vector<std::uint8_t>>> done;
  catalog::thumb_location where{kTestPack, 1000, 200};
  auto flag = thumbs.request(where, 0, [&](mv::result<std::vector<std::uint8_t>> got) { done.set_value(std::move(got)); });
  auto got = done.get_future().get();
  REQUIRE(got);
  CHECK(std::string(got->begin(), got->end()) == r.pack_bytes.substr(1000, 200));
}

TEST_CASE("sample: a swapped original or tile pack is refused, and nothing of it is handed over", "[mobile-link]") {
  sample_rig r;
  std::string got;
  SECTION("an original") {
    write_file(r.flat(kSampleMediaRoot, "2024/pic.bin"), std::string(70000, 'q'));  // same size, other bytes
    mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder);
    REQUIRE(l);
    mv_sync_report sync{};
    REQUIRE(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_OK);
    CHECK(mv_file_read(l, 1, 0, UINT64_MAX, 0, nullptr, collect, &got) != MV_LINK_OK);
    CHECK(got.empty());
    CHECK(mv_file_read(l, 1, 100, 10, 0, nullptr, collect, &got) != MV_LINK_OK);
    CHECK(got.empty());
    mv_link_close(l);
  }
  SECTION("a tile pack") {
    std::string swapped = r.pack_bytes;
    swapped[1050] = '#';
    write_file(r.flat(kSampleCatalogueRoot, std::string("thumbs/") + kTestPack), swapped);
    auto remote = r.remote();
    mob::thumb_cache thumbs((r.dir.root / "tiles").string(), 1 << 20, remote);
    thumbs.set_catalogue_root(kSampleCatalogueRoot);
    std::promise<mv::result<std::vector<std::uint8_t>>> done;
    auto flag = thumbs.request(catalog::thumb_location{kTestPack, 1000, 200}, 0,
                               [&](mv::result<std::vector<std::uint8_t>> g) { done.set_value(std::move(g)); });
    CHECK_FALSE(done.get_future().get());
  }
  SECTION("a file the list does not name is never fetched") {
    write_file(r.folder.dir / *mob::sample::flat_name(kSampleMediaRoot, "2024/other.bin"), "anything");
    auto remote = r.remote();
    const int before = r.folder.fetches;
    auto read = remote.read_range(kSampleMediaRoot, "2024/other.bin", 0, UINT64_MAX,
                                  [&](std::uint64_t, std::span<const std::uint8_t>) { return true; }, nullptr, false);
    REQUIRE_FALSE(read);
    CHECK(read.error() == mv::status::not_found);
    const auto asked = r.folder.asked_now();
    for (std::size_t i = static_cast<std::size_t>(before); i < asked.size(); ++i) CHECK(asked[i].find("other.bin") == std::string::npos);
  }
}

TEST_CASE("sample: a whole-file download a reader cancels is resumed by the next, not begun again", "[mobile-link]") {
  sample_rig r;
  auto remote = r.remote();
  const std::string want = read_all(r.photos / "2024" / "clip.bin");
  mob::cancel_flag stop;
  r.folder.trip = &stop;
  r.folder.trip_at = r.folder.served + 6 * 1024 * 1024;  // a seek cancels the read at 6 of 8 MB
  std::string got;
  const mob::byte_sink keep = [&](std::uint64_t, std::span<const std::uint8_t> b) {
    got.append(reinterpret_cast<const char*>(b.data()), b.size());
    return true;
  };
  auto first = remote.read_range(kSampleMediaRoot, "2024/clip.bin", 0, 4096, keep, &stop, false);
  REQUIRE_FALSE(first);
  CHECK(first.error() == mv::status::cancelled);
  CHECK(got.empty());  // nothing unverified is handed over
  r.folder.trip = nullptr;
  const std::uint64_t before = r.folder.served.load();
  REQUIRE(remote.read_range(kSampleMediaRoot, "2024/clip.bin", 5000000, 1000, keep, nullptr, false));
  CHECK(r.folder.served - before == 2 * 1024 * 1024);  // only the rest came over the network
  CHECK(got == want.substr(5000000, 1000));
  // And from then on it is read from the phone: no more bytes from the network.
  const std::uint64_t after = r.folder.served.load();
  got.clear();
  REQUIRE(remote.read_range(kSampleMediaRoot, "2024/clip.bin", 0, UINT64_MAX, keep, nullptr, false));
  CHECK(got == want);
  CHECK(r.folder.served == after);
}

TEST_CASE("sample: a reader waiting for another's download stops on its own cancel", "[mobile-link]") {
  sample_rig r;
  std::atomic<bool> release{false}, started{false};
  auto inner = r.folder.as_fetch();
  // The first reader's download hangs in the network until released.
  mob::sample::fetch_fn slow = [&](const std::string& url, std::uint64_t at, std::uint64_t length,
                                   const mob::byte_sink& sink, const std::function<bool()>& cancel) -> mv::expected {
    if (url.find("clip.bin") != std::string::npos && !release) {
      started = true;
      while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return inner(url, at, length, sink, cancel);
  };
  mob::sample::static_remote remote(kTestBase, slow, r.cfg.publisher_key, r.cfg.library_id,
                                    (r.dir.root / "verified").string());
  const mob::byte_sink drop = [](std::uint64_t, std::span<const std::uint8_t>) { return true; };
  std::thread first([&] { (void)remote.read_range(kSampleMediaRoot, "2024/clip.bin", 0, 10, drop, nullptr, false); });
  for (int i = 0; i < 2000 && !started; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  if (!started) {
    release = true;
    first.join();
    FAIL("the first reader never reached the network");
  }
  mob::cancel_flag mine;
  mine.stop = true;
  const auto t0 = std::chrono::steady_clock::now();
  auto second = remote.read_range(kSampleMediaRoot, "2024/clip.bin", 0, 10, drop, &mine, false);
  const auto waited = std::chrono::steady_clock::now() - t0;
  release = true;
  first.join();
  REQUIRE_FALSE(second);
  CHECK(second.error() == mv::status::cancelled);
  CHECK(waited < std::chrono::seconds(2));  // gave up on its own cancel, not after the other's download
}

TEST_CASE("sample: verified copies stay under their budget and count in the cache size", "[mobile-link]") {
  sample_rig r;
  {
    auto remote = r.remote(9 * 1024 * 1024);  // room for the 8 MB clip or the photo, not both and more
    const mob::byte_sink drop = [](std::uint64_t, std::span<const std::uint8_t>) { return true; };
    REQUIRE(remote.read_range(kSampleMediaRoot, "2024/pic.bin", 0, 10, drop, nullptr, false));
    REQUIRE(remote.read_range(kSampleMediaRoot, "2024/clip.bin", 0, 10, drop, nullptr, false));
    CHECK(remote.verified_bytes() <= 9 * 1024 * 1024);
    CHECK(remote.verified_bytes() >= 8 * 1024 * 1024);  // the one just read stays
  }
  // Through the C ABI: the cache size the app shows includes them.
  mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder);
  REQUIRE(l);
  mv_sync_report sync{};
  REQUIRE(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_OK);
  const std::uint64_t before = mv_thumb_bytes_used(l);
  std::string got;
  REQUIRE(mv_file_read(l, 1, 0, 10, 0, nullptr, collect, &got) == MV_LINK_OK);
  CHECK(mv_thumb_bytes_used(l) >= before + 70000);
  mv_link_close(l);
}

TEST_CASE("sample: a file republished with the same name and size is fetched again, not served from the old copy", "[mobile-link]") {
  sample_rig r;
  const mob::byte_sink drop = [](std::uint64_t, std::span<const std::uint8_t>) { return true; };
  std::string got;
  const mob::byte_sink keep = [&](std::uint64_t, std::span<const std::uint8_t> b) {
    got.append(reinterpret_cast<const char*>(b.data()), b.size());
    return true;
  };
  {
    auto remote = r.remote();
    REQUIRE(remote.read_range(kSampleMediaRoot, "2024/pic.bin", 0, 10, drop, nullptr, false));
  }
  // The publisher replaces it (--clobber): same name, same size, other bytes, a new signed list.
  write_file(r.photos / "2024" / "pic.bin", std::string(70000, 'n'));
  r.folder.fill(r.dir.root / "nas" / ".mediaviewer", r.photos, "Photos", r.pub.library_id, r.pub.secret);
  auto remote = r.remote();  // the same verified folder, the new list
  REQUIRE(remote.read_range(kSampleMediaRoot, "2024/pic.bin", 0, 10, keep, nullptr, false));
  CHECK(got == std::string(10, 'n'));
}

TEST_CASE("sample: a transport that sends more than the list says is refused and nothing of it is kept", "[mobile-link]") {
  sample_rig r;
  write_file(r.flat(kSampleMediaRoot, "2024/pic.bin"), std::string(70001, 'p'));  // after signing
  auto inner = r.folder.as_fetch();
  // A host that ignores the length asked for and sends the whole file.
  mob::sample::fetch_fn sloppy = [&](const std::string& url, std::uint64_t at, std::uint64_t, const mob::byte_sink& sink,
                                     const std::function<bool()>& cancel) { return inner(url, at, UINT64_MAX, sink, cancel); };
  mob::sample::static_remote remote(kTestBase, sloppy, r.cfg.publisher_key, r.cfg.library_id,
                                    (r.dir.root / "verified").string());
  auto read = remote.read_range(kSampleMediaRoot, "2024/pic.bin", 0, 10,
                                [](std::uint64_t, std::span<const std::uint8_t>) { return true; }, nullptr, false);
  REQUIRE_FALSE(read);
  CHECK(read.error() == mv::status::corrupt);
  std::size_t kept = 0;
  std::error_code ec;
  for (fs::directory_iterator it(r.dir.root / "verified", ec), end; !ec && it != end; it.increment(ec)) ++kept;
  CHECK(kept == 0);
}

TEST_CASE("sample: after Forget a reader makes nothing on disk", "[mobile-link]") {
  sample_rig r;
  auto remote = r.remote();
  REQUIRE(remote.connect(nullptr));
  remote.shut_down();
  auto read = remote.read_range(kSampleMediaRoot, "2024/pic.bin", 0, 10,
                                [](std::uint64_t, std::span<const std::uint8_t>) { return true; }, nullptr, false);
  CHECK_FALSE(read);
  CHECK_FALSE(fs::exists(r.dir.root / "verified"));
}

TEST_CASE("sample: Forget waits for the readers in flight, and nothing of theirs is left after the removal", "[mobile-link]") {
  sample_rig r;
  auto inner = r.folder.as_fetch();
  for (int round = 0; round < 20; ++round) {
    const fs::path dir = r.dir.root / ("verified-" + std::to_string(round));
    // A slow line: each chunk takes a moment, so shut_down lands in the middle of downloads.
    mob::sample::fetch_fn slow = [&](const std::string& url, std::uint64_t at, std::uint64_t length,
                                     const mob::byte_sink& sink, const std::function<bool()>& stop) -> mv::expected {
      return inner(url, at, length,
                   [&](std::uint64_t o, std::span<const std::uint8_t> b) {
                     std::this_thread::sleep_for(std::chrono::microseconds(200));
                     return !(stop && stop()) && sink(o, b);
                   },
                   stop);
    };
    mob::sample::static_remote remote(kTestBase, slow, r.cfg.publisher_key, r.cfg.library_id, dir.string());
    REQUIRE(remote.connect(nullptr));
    std::vector<std::thread> readers;
    for (const char* rel : {"2024/clip.bin", "2024/pic.bin", "2024/clip.bin", "2024/pic.bin"}) {
      readers.emplace_back([&remote, rel] {
        (void)remote.read_range(kSampleMediaRoot, rel, 0, 10,
                                [](std::uint64_t, std::span<const std::uint8_t>) { return true; }, nullptr, false);
      });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(round % 5 * 3));
    remote.shut_down();  // Forget: stop and wait
    std::error_code ec;
    fs::remove_all(dir, ec);  // what LinkConnection.removeLibrary does next
    for (auto& t : readers) t.join();
    CHECK_FALSE(fs::exists(dir));
    // And a reader that comes after does nothing to disk.
    CHECK_FALSE(remote.read_range(kSampleMediaRoot, "2024/pic.bin", 0, 10,
                                  [](std::uint64_t, std::span<const std::uint8_t>) { return true; }, nullptr, false));
    CHECK_FALSE(fs::exists(dir));
  }
}

TEST_CASE("sample: Forget does not return while a reader is still inside its download", "[mobile-link]") {
  sample_rig r;
  auto inner = r.folder.as_fetch();
  std::atomic<int> parked{0}, finishing{0};
  // Each download stops in its first chunk and stays there until it sees Forget.
  mob::sample::fetch_fn parking = [&](const std::string& url, std::uint64_t at, std::uint64_t length,
                                      const mob::byte_sink& sink, const std::function<bool()>& stop) -> mv::expected {
    if (url.find("files.json") != std::string::npos) return inner(url, at, length, sink, stop);
    bool first = true;
    return inner(url, at, length,
                 [&](std::uint64_t o, std::span<const std::uint8_t> b) {
                   if (first) {
                     first = false;
                     ++parked;
                     while (!stop()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                     std::this_thread::sleep_for(std::chrono::milliseconds(50));  // slow to notice: still in flight
                     ++finishing;  // counted inside the read, before it leaves: shut_down must wait past this
                     return false;
                   }
                   return sink(o, b);
                 },
                 stop);
  };
  mob::sample::static_remote remote(kTestBase, parking, r.cfg.publisher_key, r.cfg.library_id,
                                    (r.dir.root / "verified").string());
  REQUIRE(remote.connect(nullptr));
  std::vector<std::thread> readers;
  // However the test ends, the readers are released and joined: a thread left joinable would
  // terminate the whole binary.
  struct cleanup {
    mob::sample::static_remote& remote;
    std::vector<std::thread>& threads;
    ~cleanup() {
      remote.shut_down();
      for (auto& t : threads) {
        if (t.joinable()) t.join();
      }
    }
  } guard{remote, readers};
  for (const char* rel : {"2024/clip.bin", "2024/pic.bin"}) {
    readers.emplace_back([&remote, rel] {
      (void)remote.read_range(kSampleMediaRoot, rel, 0, 10, [](std::uint64_t, std::span<const std::uint8_t>) { return true; },
                              nullptr, false);
    });
  }
  for (int i = 0; i < 2000 && parked < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  REQUIRE(parked == 2);
  remote.shut_down();
  CHECK(finishing == 2);  // it waited for both: neither was still inside its download when it returned
}

TEST_CASE("thumb cache: after shut_down no tile is written, even from a read already in flight", "[mobile-link]") {
  scratch dir;
  struct held final : mob::remote_file {
    std::atomic<bool> release{false}, reading{false};
    mv::result<std::vector<mv::driftwire::serve::root_info>> roots() override { return mv::err(mv::status::io); }
    mv::result<std::vector<mv::driftwire::serve::list_entry>> list(const std::string&, const std::string&) override {
      return mv::err(mv::status::io);
    }
    mv::result<mv::driftwire::serve::stat_info> stat(const std::string&, const std::string&) override { return mv::err(mv::status::io); }
    mv::expected read_range(const std::string&, const std::string&, std::uint64_t at, std::uint64_t length,
                            const mob::byte_sink& sink, const mob::cancel_flag*, bool) override {
      reading = true;
      while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length), 7);
      return sink(at, bytes) ? mv::expected{} : mv::err(mv::status::cancelled);
    }
  } remote;
  const fs::path tiles = dir.root / "tiles";
  {
    mob::thumb_cache thumbs(tiles.string(), 1 << 20, remote);
    thumbs.set_catalogue_root("c0c0c0c0c0c0c0c0");
    std::promise<void> done;
    auto flag = thumbs.request(catalog::thumb_location{kTestPack, 100, 50}, 0, [&](auto) { done.set_value(); });
    while (!remote.reading) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    thumbs.shut_down();  // Forget, with the read still out
    // The folder is left in place here, so any write at all would show: removeItem lists, then
    // deletes, and a write between the two is the one that outlives Forget.
    remote.release = true;  // the read comes back after shut_down returned
    done.get_future().wait();
  }
  std::size_t files = 0;
  std::error_code ec;
  for (fs::directory_iterator it(tiles, ec), end; !ec && it != end; it.increment(ec)) ++files;
  CHECK(files == 0);
}

TEST_CASE("sample: Forget through the C ABI stops a tile write whose read has already come back", "[mobile-link]") {
  sample_rig r;
  mv_mobile_link* l = open_static(r.cfg, r.cache, r.folder);
  REQUIRE(l);
  mv_sync_report sync{};
  REQUIRE(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_OK);
  // Declared before the guard, so they outlive the worker the guard joins.
  std::atomic<bool> parked{false}, release{false};
  std::promise<int32_t> done;
  mv_cancel* cancel = nullptr;
  // However the test ends: the worker is let go, the link is shut and closed (which joins the
  // worker, so nothing it captured is used after this scope), and the hook is cleared.
  struct teardown {
    std::atomic<bool>& release;
    mv_mobile_link*& link;
    mv_cancel*& cancel;
    ~teardown() {
      release = true;
      if (link) {
        mv_link_shut_down(link);
        mv_link_close(link);
      }
      mv_cancel_free(cancel);
      mob::testing::set_tile_write_hook({});
    }
  } guard{release, l, cancel};
  mob::testing::set_tile_write_hook([&] {
    parked = true;
    while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  });
  REQUIRE(mv_thumb_request(l, 1, 0, [](void* ctx, int32_t status, const uint8_t*, size_t) {
            static_cast<std::promise<int32_t>*>(ctx)->set_value(status);
          }, &done, &cancel) == MV_LINK_OK);
  for (int i = 0; i < 5000 && !parked; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  REQUIRE(parked);  // the pack read is back; its tile is not written yet
  mv_link_shut_down(l);  // Forget
  release = true;        // the worker goes on to write, after Forget
  CHECK(done.get_future().get() == MV_LINK_OK);  // the caller still gets its bytes
  std::size_t tiles = 0;
  std::error_code ec;
  for (fs::directory_iterator it(r.cache, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->is_regular_file()) ++tiles;
  }
  CHECK(tiles == 0);  // nothing written into the folder Forget removes next
}

// ---- the sound text tower's download (docs/plans/mobile.md §9, "Sound search") ------------------

namespace {

std::string read_text(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

std::string sha_hex(std::string_view bytes) {
  unsigned char h[crypto_hash_sha256_BYTES];
  crypto_hash_sha256(h, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
  return catalog::to_hex(std::span<const std::uint8_t>(h, sizeof h));
}

// A release in memory: the files by URL, every request seen, and a way to make one fail.
struct fake_release {
  std::map<std::string, std::string> files;
  std::vector<std::pair<std::string, uint64_t>> asked;  // url, from
  int32_t answer = MV_LINK_OK;
  std::size_t cut_after = SIZE_MAX;  // stop delivering after this many bytes in all (a dropped line)
  std::size_t sent = 0;
};

int32_t fake_fetch(void* ctx, const char* url, uint64_t at, uint64_t length, mv_sink_fn sink, void* sink_ctx,
                   mv_stopped_fn stopped, void* stopped_ctx) {
  auto* r = static_cast<fake_release*>(ctx);
  r->asked.emplace_back(url, at);
  if (r->answer != MV_LINK_OK) return r->answer;
  const auto it = r->files.find(url);
  if (it == r->files.end()) return MV_LINK_NOT_FOUND;
  const std::string& body = it->second;
  const uint64_t end = length == UINT64_MAX ? body.size() : std::min<uint64_t>(body.size(), at + length);
  for (uint64_t i = at; i < end; i += 3) {  // small chunks, so `allowed` is asked often
    if (stopped && stopped(stopped_ctx)) return MV_LINK_CANCELLED;
    if (r->sent >= r->cut_after) return MV_LINK_UNREACHABLE;
    const std::size_t n = static_cast<std::size_t>(std::min<uint64_t>(3, end - i));
    if (!sink(sink_ctx, i - at, reinterpret_cast<const uint8_t*>(body.data() + i), n)) return MV_LINK_CANCELLED;
    r->sent += n;
  }
  return MV_LINK_OK;
}

struct sound_fixture {
  fs::path root = fs::temp_directory_path() / ("mv-sound-" + std::to_string(reinterpret_cast<std::uintptr_t>(this)));
  std::string a = "model file A, the first", b = "tokens: the second file, a little longer";
  std::string sa = sha_hex(a), sb = sha_hex(b);  // the pin's views point here
  std::array<mob::sound::pinned_file, 2> pin{};
  fake_release release;
  sound_fixture() {
    fs::remove_all(root);
    fs::create_directories(root);
    pin = {{{"a.bin", sa, a.size()}, {"b.txt", sb, b.size()}}};
    release.files["https://example.invalid/r/a.bin"] = a;
    release.files["https://example.invalid/r/b.txt"] = b;
  }
  ~sound_fixture() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
  std::string library() const { return root.string(); }
  fs::path dir() const { return fs::path(mob::sound::folder(library())); }
  int32_t fetch(mv_sync_allowed_fn allowed = nullptr, void* ctx = nullptr, const mob::cancel_flag* cancel = nullptr) {
    return mob::sound::fetch_all(library(), "https://example.invalid/r/", &fake_fetch, &release, cancel, allowed, nullptr, ctx,
                                 pin);
  }
};

int32_t never(void*) { return 0; }

}  // namespace

TEST_CASE("sound tower: downloaded, hashed and recorded; a second run asks for nothing", "[mobile-link]") {
  sound_fixture f;
  REQUIRE(f.fetch() == MV_LINK_OK);
  CHECK(mob::sound::ready(f.dir().string(), f.pin));
  CHECK(read_text(f.dir() / "a.bin") == f.a);
  CHECK(read_text(f.dir() / "b.txt") == f.b);
  CHECK_FALSE(fs::exists(f.dir() / "a.bin.part"));
  CHECK(mob::sound::bytes_on_disk(f.library()) >= f.a.size() + f.b.size());
  f.release.asked.clear();
  REQUIRE(f.fetch() == MV_LINK_OK);
  CHECK(f.release.asked.empty());
}

TEST_CASE("sound tower: a dropped download resumes where it stopped", "[mobile-link]") {
  sound_fixture f;
  f.release.cut_after = f.a.size() + 7;  // all of a, then part of b
  CHECK(f.fetch() == MV_LINK_UNREACHABLE);
  CHECK(fs::exists(f.dir() / "a.bin"));
  REQUIRE(fs::exists(f.dir() / "b.txt.part"));
  const auto have = fs::file_size(f.dir() / "b.txt.part");
  CHECK(have > 0);
  f.release.cut_after = SIZE_MAX;
  f.release.asked.clear();
  REQUIRE(f.fetch() == MV_LINK_OK);
  REQUIRE(f.release.asked.size() == 1);
  CHECK(f.release.asked[0].first == "https://example.invalid/r/b.txt");
  CHECK(f.release.asked[0].second == have);
  CHECK(read_text(f.dir() / "b.txt") == f.b);
}

TEST_CASE("sound tower: a file that is not the pinned one is deleted, never kept or resumed", "[mobile-link]") {
  sound_fixture f;
  f.release.files["https://example.invalid/r/b.txt"] = std::string(f.b.size(), 'x');  // the right size, not the file
  CHECK(f.fetch() == MV_LINK_REJECTED);
  CHECK_FALSE(fs::exists(f.dir() / "b.txt"));
  CHECK_FALSE(fs::exists(f.dir() / "b.txt.part"));
  CHECK_FALSE(mob::sound::ready(f.dir().string(), f.pin));
  // A verified record left by hand does not make a wrong file right either.
  std::ofstream(f.dir() / "b.txt", std::ios::binary) << std::string(f.b.size(), 'x');
  CHECK(f.fetch() == MV_LINK_REJECTED);
  CHECK_FALSE(fs::exists(f.dir() / "b.txt"));
}

TEST_CASE("sound tower: no bytes move while the Wi-Fi rule says no, and a gone pin says so", "[mobile-link]") {
  sound_fixture f;
  CHECK(f.fetch(&never) == MV_LINK_WAITING);
  CHECK(f.release.asked.empty());
  CHECK_FALSE(fs::exists(f.dir() / "a.bin.part"));
  f.release.files.erase("https://example.invalid/r/b.txt");
  CHECK(f.fetch() == MV_LINK_NOT_FOUND);
  CHECK_FALSE(mob::sound::ready(f.dir().string(), f.pin));
  mob::cancel_flag stop;
  stop.stop = true;
  CHECK(f.fetch(nullptr, nullptr, &stop) == MV_LINK_CANCELLED);
}

TEST_CASE("sound tower: an older pin's files are cleared, the record is per pin", "[mobile-link]") {
  sound_fixture f;
  fs::create_directories(f.dir());
  std::ofstream(f.dir() / "old-text.onnx") << "an older tower";
  std::ofstream(f.dir() / std::string(mob::sound::kVerified)) << "old-text.onnx 00\n";
  REQUIRE(f.fetch() == MV_LINK_OK);
  CHECK_FALSE(fs::exists(f.dir() / "old-text.onnx"));
  CHECK(read_text(f.dir() / std::string(mob::sound::kVerified)) == mob::sound::verified_text(f.pin));
  CHECK_FALSE(mob::sound::ready(f.dir().string()));  // the app's own pin is another
}

TEST_CASE("sound tower: wanted only for a catalogue whose clips the pinned tower answers", "[mobile-link]") {
  const fs::path root = fs::temp_directory_path() / "mv-sound-wanted";
  fs::remove_all(root);
  fs::create_directories(root);
  const auto make = [&](const std::string& spec) {
    fs::remove(root / "catalog.db");
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open((root / "catalog.db").string().c_str(), &db) == SQLITE_OK);
    const std::string sql = "CREATE TABLE frames(id INTEGER PRIMARY KEY, asset_id INTEGER, spec TEXT);"
                            "CREATE INDEX frames_spec ON frames(spec);"
                            "INSERT INTO frames(asset_id, spec) VALUES(1, 'clip-vit-l14/fp16/pre1'), (2, '" + spec + "');";
    REQUIRE(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
  };
  make(std::string(mob::sound::kSpec));
  CHECK(mv_sound_wanted(root.string().c_str()) == 1);
  make("clap-other/fp16/pre1");
  CHECK(mv_sound_wanted(root.string().c_str()) == 0);
  CHECK(mv_sound_wanted((root / "missing").string().c_str()) == 0);
  CHECK(mv_sound_wanted(nullptr) == 0);
  CHECK(mv_sound_total_bytes() == mob::sound::total_bytes());
  CHECK(std::string(mv_sound_base()).back() == '/');
  fs::remove_all(root);
}

namespace {

constexpr const char* kPhoneRelayKey = "mobile-loopback-relay-key-0123";

std::string with_relay(const std::string& qr, const std::string& relay_json) {
  // The code's JSON with a "relay" member added, encoded again.
  const std::string b64 = qr.substr(std::strlen("mediaviewer://pair#"));
  std::string json(b64.size(), '\0');
  std::size_t n = 0;
  REQUIRE(sodium_base642bin(reinterpret_cast<unsigned char*>(json.data()), json.size(), b64.data(), b64.size(), nullptr, &n,
                            nullptr, sodium_base64_VARIANT_URLSAFE_NO_PADDING) == 0);
  json.resize(n);
  json.pop_back();  // the closing brace
  json += ",\"relay\":" + relay_json + "}";
  std::string out(sodium_base64_ENCODED_LEN(json.size(), sodium_base64_VARIANT_URLSAFE_NO_PADDING), '\0');
  sodium_bin2base64(out.data(), out.size(), reinterpret_cast<const unsigned char*>(json.data()), json.size(),
                    sodium_base64_VARIANT_URLSAFE_NO_PADDING);
  out.resize(std::strlen(out.c_str()));
  return "mediaviewer://pair#" + out;
}

// The rig's service, started again waiting at a loopback relay (never a public one).
std::unique_ptr<dw::relay::server> relay_for(rig& r) {
  dw::relay::server::options ro;
  ro.key = kPhoneRelayKey;
  ro.loopback_only = true;
  auto started = dw::relay::server::start(ro);
  REQUIRE(started);
  const std::string key = kPhoneRelayKey;
  REQUIRE(r.store->put(serve::kRelayKeyName, std::vector<std::uint8_t>(key.begin(), key.end())));
  r.srv.reset();
  r.relay_address = "127.0.0.1:" + std::to_string((*started)->port());
  r.start();
  return std::move(*started);
}

}  // namespace

// ---- file mode (docs/plans/phone-in-the-app.md §4) ----------------------------------------------

namespace {

mv_mobile_link* open_link(const std::string& cache, const mob::sync_config& cfg, const mob::service_config& service) {
  mv_link_config c{};
  c.library_dir = cfg.library_dir.c_str();
  c.cache_dir = cache.c_str();
  c.library_id = cfg.library_id.c_str();
  c.local = service.local.c_str();
  c.public_name = service.public_name.c_str();
  c.device_name = service.device_name.c_str();
  c.identity = service.identity.data();
  c.access_key = service.access_key.data();
  c.device_key = service.device_key.data();
  c.publisher_key = cfg.publisher_key.data();
  return mv_link_open(&c);
}

using hit_list = std::vector<std::pair<std::size_t, std::string>>;

hit_list hits_of(const std::vector<mob::files::index::hit>& hits) {
  hit_list out;
  for (const auto& h : hits) out.emplace_back(h.index, h.why);
  return out;
}

}  // namespace

TEST_CASE("link payload: the person's own relay is read when there, and an old code still parses", "[mobile-link]") {
  rig r;
  const std::string plain = payload_text(r, 2000000000);
  const auto old = mob::parse_pair_payload(plain);
  REQUIRE(old);
  CHECK(old->relay.empty());
  const auto with = mob::parse_pair_payload(with_relay(plain, R"({"address":"relay.example.com:7879"})"));
  REQUIRE(with);
  CHECK(with->relay == "relay.example.com:7879");
  CHECK(with->fingerprint == old->fingerprint);  // the relay is not part of what is compared
  // A relay that is not an address is left out, never a reason to refuse the code.
  for (const char* bad : {R"({"address":"no-port"})", R"({"address":"a:0"})", R"("relay.example.com:7879")", R"({"address":7})"}) {
    const auto p = mob::parse_pair_payload(with_relay(plain, bad));
    REQUIRE(p);
    CHECK(p->relay.empty());
  }
  mv_pair_info info;
  REQUIRE(mv_pair_parse(with_relay(plain, R"({"address":"relay.example.com:7879"})").c_str(), 0, &info) == MV_LINK_OK);
  CHECK(std::string(info.relay) == "relay.example.com:7879");
}

TEST_CASE("link race: with no direct route, the phone gets in through its own relay; with one, the direct route wins", "[mobile-link]") {
  rig r;
  r.pair_now();
  auto rendezvous = relay_for(r);
  const std::string relay = "127.0.0.1:" + std::to_string(rendezvous->port());
  // Direct routes dead: in through the relay, end to end, and reads work.
  mob::service_config c = r.config();
  c.local = "127.0.0.1:1";
  c.public_name = "localhost:1";
  c.relay = relay;
  bool got_in = false;
  for (int i = 0; i < 40 && !got_in; ++i) {  // the service's waiter registers a moment after it starts
    mob::link_session s(c);
    mob::route_report report;
    const auto t0 = std::chrono::steady_clock::now();
    if (s.connect(report, nullptr, 6000)) {
      got_in = true;
      // Every direct route refused at once: the relay did not wait out its 1.5 s.
      CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1400));
      CHECK(report.relayed);
      CHECK(report.over_internet);
      CHECK(report.address == relay);
      auto roots = s.roots();
      REQUIRE(roots);
      CHECK_FALSE(roots->empty());
      std::string got;
      REQUIRE(s.read_range("a1a1a1a1a1a1a1a1", "2024/pic.bin", 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t> b) {
        got.append(reinterpret_cast<const char*>(b.data()), b.size());
        return true;
      }, nullptr, false));
      CHECK(got == std::string(70000, 'p'));
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  }
  CHECK(got_in);
  // A working direct route: it wins, the relay is never asked.
  mob::service_config direct = r.config();
  direct.relay = relay;
  mob::link_session d(direct);
  mob::route_report report;
  REQUIRE(d.connect(report));
  CHECK_FALSE(report.relayed);
  CHECK(report.address != relay);  // either direct route, never the relay
  // Another phone with the access key but not paired: the relay has no waiter for it.
  mob::service_config stranger = c;
  stranger.device_key = random_key();
  mob::link_session st(stranger);
  mob::route_report none;
  CHECK_FALSE(st.connect(none, nullptr, 4000));
}

TEST_CASE("link race: once in through the relay, a reconnect does not wait out the relay's delay again",
          "[mobile-link]") {
  // Where the phone is, direct SYNs vanish (no refusal): each connect waited the relay's whole
  // 1.5 s before trying it. Before this, every reconnect did again.
  rig r;
  r.pair_now();
  auto rendezvous = relay_for(r);
  const std::string relay = "127.0.0.1:" + std::to_string(rendezvous->port());
  auto silent = dw::net::listen(true);  // takes the connection and never says a word
  REQUIRE(silent);
  mob::service_config c = r.config();
  c.local = "127.0.0.1:" + std::to_string((*silent)->port());
  c.public_name = c.local;
  c.relay = relay;
  // Far apart, so a loaded machine cannot blur them: the relay's usual turn, and once relayed.
  c.relay_delay_ms = 4000;
  c.relay_again_ms = 0;
  // The service's waiter at the relay (registered a moment after it starts, again after each use).
  const auto waiter_there = [&] {
    for (int i = 0; i < 500; ++i) {
      if (rendezvous->snapshot().waiting >= 1) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
  };
  REQUIRE(waiter_there());
  mob::link_session s(c);
  mob::route_report report;
  auto t0 = std::chrono::steady_clock::now();
  REQUIRE(s.connect(report, nullptr, 6000));
  CHECK(report.relayed);
  CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(4000));  // the relay waited its turn
  // The service registers its waiter again; the link is lost and made again.
  REQUIRE(waiter_there());
  t0 = std::chrono::steady_clock::now();
  REQUIRE(s.reconnect(report, nullptr, 6000));
  CHECK(report.relayed);
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2000));  // not its 4 s again
  REQUIRE(s.roots());
}

TEST_CASE("pairing: a new code is never redeemed through the relay", "[mobile-link]") {
  rig r;
  auto rendezvous = relay_for(r);
  mob::service_config c = r.config();
  c.local = "127.0.0.1:1";
  c.public_name = "localhost:1";
  c.relay = "127.0.0.1:" + std::to_string(rendezvous->port());
  const std::string code = serve::issue_pair_code(*r.store, 600, std::time(nullptr));
  mob::route_report report;
  CHECK_FALSE(mob::pair_device(c, code, report, nullptr, 3000));
  CHECK_FALSE(report.relayed);
}

// ---- a direct path after the relay (docs/plans/nas-relay.md §9): loopback only ----------------

namespace {

mob::service_config relayed_only(rig& r, const dw::relay::server& rendezvous) {
  mob::service_config c = r.config();
  c.local = "127.0.0.1:1";
  c.public_name = "localhost:1";
  c.relay = "127.0.0.1:" + std::to_string(rendezvous.port());
  c.upgrade = true;
  c.loopback_only = true;
  return c;
}

bool connect_relayed(mob::link_session& s, mob::route_report& report) {
  for (int i = 0; i < 40; ++i) {  // the service's waiter registers a moment after it starts
    if (s.connect(report, nullptr, 6000)) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  return false;
}

}  // namespace

TEST_CASE("link: a copy's lane is a session of its own on a direct route, none through the relay", "[mobile-link]") {
  rig r;
  r.pair_now();
  {
    mob::link_session s(r.config());
    mob::route_report rep;
    CHECK(s.open_lane(nullptr) == nullptr);  // no live link: nothing to follow
    REQUIRE(s.connect(rep));
    auto lane = s.open_lane(nullptr);
    REQUIRE(lane);
    std::string got;
    REQUIRE(lane->read_range("a1a1a1a1a1a1a1a1", "2024/pic.bin", 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t> b) {
      got.append(reinterpret_cast<const char*>(b.data()), b.size());
      return true;
    }, nullptr, true));
    CHECK(got == std::string(70000, 'p'));
    // Forget on the link ends its lanes too.
    s.shut_down();
    CHECK_FALSE(lane->read_range("a1a1a1a1a1a1a1a1", "2024/pic.bin", 0, UINT64_MAX,
                                 [](std::uint64_t, std::span<const std::uint8_t>) { return true; }, nullptr, true));
  }
  auto rendezvous = relay_for(r);
  mob::link_session relayed(relayed_only(r, *rendezvous));
  relayed.set_upgrade_policy(true, false);  // held on the relay
  mob::route_report report;
  REQUIRE(connect_relayed(relayed, report));
  REQUIRE(report.relayed);
  CHECK(relayed.open_lane(nullptr) == nullptr);
}

// A rig whose service also takes sessions over UDP (options::udp).
void with_udp(rig& r) {
  r.srv.reset();
  r.udp = true;
  r.start();
}

std::string read_pic(mob::link_session& s) {
  std::string got;
  const bool ok = static_cast<bool>(s.read_range("a1a1a1a1a1a1a1a1", "2024/pic.bin", 0, UINT64_MAX,
                                                 [&](std::uint64_t, std::span<const std::uint8_t> b) {
                                                   got.append(reinterpret_cast<const char*>(b.data()), b.size());
                                                   return true;
                                                 },
                                                 nullptr, true));
  return ok ? got : std::string();
}

TEST_CASE("link udp: a direct session moves onto UDP, reads there, and opens no lanes", "[mobile-link]") {
  rig r;
  with_udp(r);
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  CHECK_FALSE(rep.udp);  // TCP first, always: the move happens behind it
  REQUIRE(s.udp_settled_for_test());
  REQUIRE(s.connect(rep));
  CHECK(rep.udp);
  CHECK(read_pic(s) == std::string(70000, 'p'));
  CHECK(r.srv->stats().udp == 1);
  CHECK(s.open_lane(nullptr) == nullptr);  // one stream that keeps its speed: no lanes beside it
}

TEST_CASE("link udp: a service that offers none, or a phone with it off, stays on TCP", "[mobile-link]") {
  {
    rig r;  // udp off
    r.pair_now();
    mob::link_session s(r.config());
    mob::route_report rep;
    REQUIRE(s.connect(rep));
    CHECK_FALSE(s.udp_settled_for_test());
    CHECK(read_pic(s) == std::string(70000, 'p'));
  }
  rig r;
  with_udp(r);
  r.pair_now();
  auto c = r.config();
  c.udp = false;
  mob::link_session s(c);
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  CHECK_FALSE(s.udp_settled_for_test());
  CHECK(read_pic(s) == std::string(70000, 'p'));
  CHECK(r.srv->stats().udp == 0);
}

TEST_CASE("link udp: a UDP session lost soon after the move leaves the next one on TCP", "[mobile-link]") {
  rig r;
  with_udp(r);
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  REQUIRE(s.udp_settled_for_test());
  s.drop_for_test();  // as an io error on the UDP client
  REQUIRE(s.connect(rep));
  CHECK_FALSE(rep.udp);
  CHECK_FALSE(s.udp_settled_for_test());  // held: no second try
  CHECK(read_pic(s) == std::string(70000, 'p'));
  CHECK(r.srv->stats().udp == 1);
}

TEST_CASE("link udp: a UDP session that died idle also leaves the next one on TCP", "[mobile-link]") {
  rig r;
  with_udp(r);
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  REQUIRE(s.udp_settled_for_test());
  s.close_live_for_test();  // nothing was reading: connect finds it closed
  REQUIRE(s.connect(rep));
  CHECK_FALSE(rep.udp);
  CHECK_FALSE(s.udp_settled_for_test());  // held, as after a drop
  CHECK(r.srv->stats().udp == 1);
}

TEST_CASE("upgrade: the relay says what it sees of a connection", "[phone-upgrade]") {
  dw::relay::server::options ro;
  ro.key = kPhoneRelayKey;
  ro.loopback_only = true;
  auto rendezvous = dw::relay::server::start(ro);
  REQUIRE(rendezvous);
  auto l = dw::net::connect({"127.0.0.1", (*rendezvous)->port()}, 3000);
  REQUIRE(l);
  const auto seen = dw::relay::ask_seen(**l, 3000);
  REQUIRE(seen);
  CHECK(seen->address == "127.0.0.1");
  CHECK(seen->port != 0);
  CHECK(seen->port != (*rendezvous)->port());
  CHECK((*rendezvous)->snapshot().asked == 1);
}

TEST_CASE("upgrade: a relayed phone moves to a direct path, and a read across the move finishes", "[phone-upgrade]") {
  rig r(300000);
  write_file(r.photos / "big.bin", std::string(8 * 1024 * 1024, 'b'));
  r.pair_now();
  auto rendezvous = relay_for(r);
  mob::link_session s(relayed_only(r, *rendezvous));
  // On mobile data with the setting off: it stays on the relay.
  s.set_upgrade_policy(true, false);
  mob::route_report report;
  REQUIRE(connect_relayed(s, report));
  REQUIRE(report.relayed);
  std::this_thread::sleep_for(std::chrono::milliseconds(800));
  REQUIRE(s.connect(report));
  CHECK(report.relayed);
  CHECK_FALSE(report.upgraded);
  CHECK(r.srv->stats().punched == 0);
  // A read on the relayed link, and the setting switched on half way through it.
  std::string got;
  bool switched = false;
  REQUIRE(s.read_range("a1a1a1a1a1a1a1a1", "big.bin", 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t> b) {
    got.append(reinterpret_cast<const char*>(b.data()), b.size());
    if (!switched && got.size() > 1024 * 1024) {
      switched = true;
      s.set_upgrade_policy(true, true);
      // Wait for the move while this read still holds the relayed client.
      for (int i = 0; i < 120; ++i) {
        mob::route_report now;
        if (s.connect(now) && now.upgraded) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
    return true;
  }, nullptr, false));
  CHECK(got.size() == 8u * 1024 * 1024);
  CHECK(got == std::string(8 * 1024 * 1024, 'b'));
  REQUIRE(s.connect(report));
  CHECK(report.upgraded);
  CHECK_FALSE(report.relayed);
  CHECK(r.srv->stats().punched >= 1);
  // Later reads go direct.
  std::string again;
  REQUIRE(s.read_range("a1a1a1a1a1a1a1a1", "2024/pic.bin", 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t> b) {
    again.append(reinterpret_cast<const char*>(b.data()), b.size());
    return true;
  }, nullptr, false));
  CHECK(again == std::string(70000, 'p'));
}

TEST_CASE("upgrade: nothing is tried on a direct route, and Forget ends a try at once", "[phone-upgrade]") {
  rig r;
  r.pair_now();
  auto rendezvous = relay_for(r);
  mob::service_config direct = r.config();
  direct.relay = "127.0.0.1:" + std::to_string(rendezvous->port());
  direct.upgrade = true;
  direct.loopback_only = true;
  mob::link_session d(direct);
  mob::route_report report;
  REQUIRE(d.connect(report));
  CHECK_FALSE(report.relayed);
  CHECK_FALSE(d.upgrade_now_for_test());
  // A relayed one with the try running: Forget does not wait out the punch.
  auto s = std::make_unique<mob::link_session>(relayed_only(r, *rendezvous));
  REQUIRE(connect_relayed(*s, report));
  const auto t0 = std::chrono::steady_clock::now();
  s->shut_down();
  s.reset();
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
}

TEST_CASE("upgrade: relayed and direct throughput, alternated", "[.phone-upgrade-bench]") {
  rig r;
  constexpr std::size_t kBytes = 64u * 1024 * 1024;
  write_file(r.photos / "bench.bin", std::string(kBytes, 'x'));
  r.pair_now();
  auto rendezvous = relay_for(r);
  const auto read_all = [&](mob::link_session& s) {
    std::size_t n = 0;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(s.read_range("a1a1a1a1a1a1a1a1", "bench.bin", 0, UINT64_MAX, [&](std::uint64_t, std::span<const std::uint8_t> b) {
      n += b.size();
      return true;
    }, nullptr, true));
    REQUIRE(n == kBytes);
    return static_cast<double>(kBytes) / 1e6 / std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  };
  for (int run = 0; run < 3; ++run) {
    mob::service_config c = relayed_only(r, *rendezvous);
    mob::link_session relayed(c);
    relayed.set_upgrade_policy(true, false);  // held on the relay
    mob::route_report report;
    REQUIRE(connect_relayed(relayed, report));
    REQUIRE(report.relayed);
    const double via_relay = read_all(relayed);
    mob::link_session moved(c);
    REQUIRE(connect_relayed(moved, report));
    for (int i = 0; i < 100 && !report.upgraded; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      REQUIRE(moved.connect(report));
    }
    REQUIRE(report.upgraded);
    const double direct = read_all(moved);
    std::printf("{\"case\":\"phone_upgrade\",\"run\":%d,\"relay_MBps\":%.0f,\"direct_MBps\":%.0f}\n", run, via_relay, direct);
  }
}

// The library copy's rate over a long, lossy TCP path (tcp_path.h: a CUBIC sender's model, the
// tests having no root for dummynet), one JSON line per run:
//   mv_mobile_link_tests "[.phone-copy-bench]"
//     MV_COPY_BENCH_MB      the generation's size (default 24)
//     MV_COPY_BENCH_RTT_MS  round trip (default 150)
//     MV_COPY_BENCH_LOSS    per segment (default 0.001)
//     MV_COPY_BENCH_MBIT    a bottleneck shared by every connection (default 0: none)
//     MV_COPY_BENCH_RUNS    (default 2)
TEST_CASE("sync: library copy throughput over an emulated long path", "[.phone-copy-bench]") {
  const auto num = [](const char* name, double fallback) {
    const char* v = std::getenv(name);
    return v && *v ? std::atof(v) : fallback;
  };
  const auto mb = static_cast<std::size_t>(num("MV_COPY_BENCH_MB", 24));
  dw::test::tcp_profile p;
  p.rtt_ms = num("MV_COPY_BENCH_RTT_MS", 150);
  p.loss = num("MV_COPY_BENCH_LOSS", 0.001);
  p.mbit = num("MV_COPY_BENCH_MBIT", 0);
  const int runs = static_cast<int>(num("MV_COPY_BENCH_RUNS", 2));
  rig r(mb * 1024 * 1024);
  r.pair_now();
  auto bn = std::make_shared<dw::test::tcp_bottleneck>(p);
  std::atomic<std::uint32_t> seed{1};
  *r.path = [&](std::unique_ptr<dw::link> l) -> std::unique_ptr<dw::link> {
    return std::make_unique<dw::test::tcp_path_link>(std::move(l), p, seed.fetch_add(1), bn);
  };
  for (int run = 0; run < runs; ++run) {
    for (const int lanes : {1, 4}) {
      auto cfg = r.sync_config();
      cfg.library_dir = (r.dir.root / ("phone-" + std::to_string(run) + "-" + std::to_string(lanes))).string();
      cfg.lanes = lanes;
      mob::link_session s(r.config());
      mob::route_report rep;
      REQUIRE(s.connect(rep));
      auto plan = mob::check_catalogue(s, cfg);
      REQUIRE(plan.outcome == mob::sync_outcome::copy_available);
      const auto t0 = std::chrono::steady_clock::now();
      REQUIRE(mob::copy_catalogue(s, cfg, plan, nullptr, nullptr) == mob::sync_outcome::installed);
      const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      std::printf("{\"case\":\"phone_copy\",\"run\":%d,\"lanes\":%d,\"rtt_ms\":%.0f,\"loss\":%.4f,\"mbit\":%.0f,\"MB\":%.1f,"
                  "\"s\":%.1f,\"MBps\":%.2f}\n",
                  run, lanes, p.rtt_ms, p.loss, p.mbit, plan.total_bytes / 1e6, secs, plan.total_bytes / 1e6 / secs);
      std::fflush(stdout);
    }
  }
}

TEST_CASE("file mode: library.json and no catalogue the phone can verify is file mode, not a failure",
          "[mobile-link][mobile-files]") {
  SECTION("no current.json") {
    rig r(300000, "Photos", false);
    r.pair_now();
    mob::link_session s(r.config());
    mob::route_report rep;
    REQUIRE(s.connect(rep));
    const auto plan = mob::check_catalogue(s, r.sync_config());
    CHECK(plan.outcome == mob::sync_outcome::no_catalogue);
    CHECK(plan.library_root == "c2c2c2c2c2c2c2c2");
  }
  SECTION("a current.json signed by a key this phone did not pin is refused, not file mode (§11.3)") {
    rig r(300000, "Photos", false);
    auto [other_pub, other_secret] = catalog::make_keypair();
    (void)other_pub;
    r.pub.publish(1, r.payload, &other_secret);
    r.pair_now();
    mob::link_session s(r.config());
    mob::route_report rep;
    REQUIRE(s.connect(rep));
    CHECK(mob::check_catalogue(s, r.sync_config()).outcome == mob::sync_outcome::rejected);
  }
  SECTION("another library's library.json is not this library: no file mode") {
    rig r(300000, "Photos", false);
    write_file(r.catalogue_home / ".mediaviewer" / "library.json", "{\"format\":1,\"library_id\":\"someone-else\"}");
    r.pair_now();
    mob::link_session s(r.config());
    mob::route_report rep;
    REQUIRE(s.connect(rep));
    CHECK(mob::check_catalogue(s, r.sync_config()).outcome == mob::sync_outcome::unreachable);
  }
  SECTION("a signed catalogue later: the next check offers it, as for any library") {
    rig r(300000, "Photos", false);
    r.pair_now();
    mob::link_session s(r.config());
    mob::route_report rep;
    REQUIRE(s.connect(rep));
    REQUIRE(mob::check_catalogue(s, r.sync_config()).outcome == mob::sync_outcome::no_catalogue);
    r.pub.publish(1, r.payload);
    CHECK(mob::check_catalogue(s, r.sync_config()).outcome == mob::sync_outcome::copy_available);
  }
}

TEST_CASE("file mode through the C ABI: the named folders, a folder's media, a file's bytes",
          "[mobile-link][mobile-files]") {
  rig r(300000, "Photos", false);
  write_file(r.photos / "Trip" / "IMG_0001.JPG", std::string(5000, 'j'));
  write_file(r.photos / "Trip" / "clip.MOV", std::string(100, 'm'));
  write_file(r.photos / "Trip" / "notes.txt", "no");
  write_file(r.photos / "Trip" / ".hidden.jpg", "no");
  write_file(r.photos / "Trip" / "song.mp3", "no");
  write_file(r.photos / "Trip" / "IMG_0001.JPG.xmp", "no");
  fs::create_directories(r.photos / "Trip" / "Day 2");
  r.pair_now();
  const auto cfg = r.sync_config();
  const auto service = r.config();
  const std::string cache = (r.dir.root / "thumbs").string();
  mv_mobile_link* l = open_link(cache, cfg, service);
  REQUIRE(l);
  mv_route_report report{};
  REQUIRE(mv_link_connect(l, nullptr, &report) == MV_LINK_OK);
  mv_sync_report sync{};
  CHECK(mv_sync_check(l, &sync) == MV_LINK_NO_CATALOGUE);
  CHECK(mv_sync_copy(l, nullptr, nullptr, nullptr, nullptr, &sync) == MV_LINK_NO_CATALOGUE);
  mv_catalogue_info info{};
  REQUIRE(mv_catalogue_read(l, &info) == MV_LINK_OK);
  CHECK(info.present == 0);  // nothing installed

  std::vector<std::pair<std::string, std::string>> roots;
  REQUIRE(mv_files_roots(l, [](void* ctx, const char* id, const char* label, int32_t offline) {
            CHECK(offline == 0);
            static_cast<std::vector<std::pair<std::string, std::string>>*>(ctx)->emplace_back(id, label);
          }, &roots) == MV_LINK_OK);
  REQUIRE(roots.size() == 1);  // the catalogue's own folder is not one to browse
  CHECK(roots[0].first == "a1a1a1a1a1a1a1a1");
  CHECK(roots[0].second == "Photos");

  struct seen {
    std::string name;
    std::uint64_t size;
    int dir;
    int kind;
  };
  std::vector<seen> entries;
  const mv_file_entry_fn collect_entries = [](void* ctx, const mv_file_entry* e) {
    static_cast<std::vector<seen>*>(ctx)->push_back({e->name, e->size, e->dir, e->kind});
  };
  REQUIRE(mv_files_list(l, "a1a1a1a1a1a1a1a1", "Trip", collect_entries, &entries) == MV_LINK_OK);
  std::sort(entries.begin(), entries.end(), [](const seen& a, const seen& b) { return a.name < b.name; });
  // Other files come as kind 3; hidden names and a sidecar do not come at all.
  REQUIRE(entries.size() == 5);
  CHECK((entries[0].name == "Day 2" && entries[0].dir == 1 && entries[0].kind == -1));
  CHECK((entries[1].name == "IMG_0001.JPG" && entries[1].size == 5000 && entries[1].kind == 0));
  CHECK((entries[2].name == "clip.MOV" && entries[2].kind == 2));
  CHECK((entries[3].name == "notes.txt" && entries[3].kind == 3));
  CHECK((entries[4].name == "song.mp3" && entries[4].kind == 3));

  entries.clear();
  REQUIRE(mv_files_list(l, "a1a1a1a1a1a1a1a1", "", collect_entries, &entries) == MV_LINK_OK);
  CHECK(entries.size() == 2);  // "2024" and "Trip"
  CHECK(mv_files_list(l, "a1a1a1a1a1a1a1a1", "../x", collect_entries, &entries) == MV_LINK_INVALID);

  std::string got;
  const mv_sink_fn collect = [](void* ctx, uint64_t, const uint8_t* data, size_t size) -> int32_t {
    static_cast<std::string*>(ctx)->append(reinterpret_cast<const char*>(data), size);
    return 1;
  };
  REQUIRE(mv_files_read(l, "a1a1a1a1a1a1a1a1", "Trip/IMG_0001.JPG", 100, 50, 0, nullptr, collect, &got) == MV_LINK_OK);
  CHECK(got == std::string(50, 'j'));
  CHECK(mv_files_read(l, "a1a1a1a1a1a1a1a1", "Trip/gone.jpg", 0, 10, 0, nullptr, collect, &got) == MV_LINK_NOT_FOUND);
  CHECK(mv_files_read(l, "a1a1a1a1a1a1a1a1", "", 0, 10, 0, nullptr, collect, &got) == MV_LINK_INVALID);

  // The folder's drive unplugged (docs/plans/self-hosted.md §6): the service marks it offline, and
  // both lists name it so, the catalogue's folder still left out of the first.
  struct row {
    std::string id, label;
    int32_t offline;
  };
  const mv_root_fn collect_rows = [](void* ctx, const char* id, const char* label, int32_t offline) {
    static_cast<std::vector<row>*>(ctx)->push_back({id, label, offline});
  };
  std::vector<row> rows;
  REQUIRE(mv_files_offline_roots(l, collect_rows, &rows) == MV_LINK_OK);
  CHECK(rows.empty());
  const fs::path away = r.dir.root / "photos-away";
  fs::rename(r.photos, away);
  REQUIRE(mv_files_roots(l, collect_rows, &rows) == MV_LINK_OK);
  REQUIRE(rows.size() == 1);
  CHECK((rows[0].id == "a1a1a1a1a1a1a1a1" && rows[0].label == "Photos" && rows[0].offline == 1));
  rows.clear();
  REQUIRE(mv_files_offline_roots(l, collect_rows, &rows) == MV_LINK_OK);
  REQUIRE(rows.size() == 1);
  CHECK((rows[0].label == "Photos" && rows[0].offline == 1));
  // Back: online again, and the folder reads as before.
  fs::rename(away, r.photos);
  rows.clear();
  REQUIRE(mv_files_roots(l, collect_rows, &rows) == MV_LINK_OK);
  REQUIRE(rows.size() == 1);
  CHECK(rows[0].offline == 0);
  rows.clear();
  REQUIRE(mv_files_offline_roots(l, collect_rows, &rows) == MV_LINK_OK);
  CHECK(rows.empty());
  entries.clear();
  CHECK(mv_files_list(l, "a1a1a1a1a1a1a1a1", "Trip", collect_entries, &entries) == MV_LINK_OK);
  mv_link_close(l);
}

TEST_CASE("file mode through the C ABI: a clip the phone can't play, converted by the service",
          "[mobile-link][mobile-files][convert]") {
  rig r(300000, "Photos", false);
  write_file(r.photos / "Old" / "tape.avi", "RIFFtapebytes");
  r.pair_now();
  mv_mobile_link* l = open_link((r.dir.root / "thumbs").string(), r.sync_config(), r.config());
  REQUIRE(l);
  mv_route_report report{};
  REQUIRE(mv_link_connect(l, nullptr, &report) == MV_LINK_OK);
  // No converter: said so, and nothing is asked.
  int32_t can = 1;
  REQUIRE(mv_link_can_convert(l, &can) == MV_LINK_OK);
  CHECK(can == 0);
  mv_convert_plan plan{};
  CHECK(mv_files_convert_plan(l, "a1a1a1a1a1a1a1a1", "Old/tape.avi", &plan) == MV_LINK_UNSUPPORTED);

  // A converter (a stand-in for the helper), and a new session hears of it.
  namespace cv = serve::convert;
  cv::service::options o;
  o.cache_dir = (r.dir.root / "convert-cache").string();
  o.ahead = 0;
  o.run.plan = [](const std::string&, std::uint32_t seg, const std::string& out) {
    std::ofstream(out, std::ios::binary) << serve::convert_plan_json({9000, seg, 3, 640, 360});
    return cv::ran::ok;
  };
  o.run.segment = [](const std::string&, std::uint32_t k, std::uint32_t, const std::string& out) {
    std::ofstream(out, std::ios::binary) << std::string(200000, static_cast<char>('a' + k));
    return cv::ran::ok;
  };
  r.srv->set_converter(cv::service::start(o));
  mv_link_close(l);
  l = open_link((r.dir.root / "thumbs").string(), r.sync_config(), r.config());
  REQUIRE(l);
  REQUIRE(mv_link_connect(l, nullptr, &report) == MV_LINK_OK);
  REQUIRE(mv_link_can_convert(l, &can) == MV_LINK_OK);
  CHECK(can == 1);
  REQUIRE(mv_files_convert_plan(l, "a1a1a1a1a1a1a1a1", "Old/tape.avi", &plan) == MV_LINK_OK);
  CHECK(plan.segments == 3);
  CHECK(plan.duration_ms == 9000);
  CHECK(plan.width == 640);
  std::string got;
  const mv_sink_fn collect = [](void* ctx, uint64_t, const uint8_t* data, size_t size) -> int32_t {
    static_cast<std::string*>(ctx)->append(reinterpret_cast<const char*>(data), size);
    return 1;
  };
  REQUIRE(mv_files_convert_read(l, "a1a1a1a1a1a1a1a1", "Old/tape.avi", 2, nullptr, collect, &got) == MV_LINK_OK);
  CHECK(got == std::string(200000, 'c'));
  CHECK(mv_files_convert_read(l, "a1a1a1a1a1a1a1a1", "Old/gone.avi", 0, nullptr, collect, &got) == MV_LINK_NOT_FOUND);
  CHECK(mv_files_convert_read(l, "a1a1a1a1a1a1a1a1", "../x.avi", 0, nullptr, collect, &got) == MV_LINK_INVALID);
  mv_link_close(l);
}

TEST_CASE("file mode: what a folder shows, by the D5 table", "[mobile-files]") {
  using mob::files::kind;
  CHECK(mob::files::kind_of("a.JPG") == kind::photo);
  CHECK(mob::files::kind_of("a.heic") == kind::photo);
  CHECK(mob::files::kind_of("a.CR3") == kind::raw);
  CHECK(mob::files::kind_of("a.mov") == kind::clip);
  CHECK(mob::files::kind_of("a.mp3") == kind::other);
  CHECK(mob::files::kind_of("a.pdf") == kind::other);
  CHECK(mob::files::kind_of("README") == kind::other);
  CHECK(mob::files::kind_of("a.CR3.xmp") == kind::none);
  CHECK(mob::files::kind_of("GX010001.LRV") == kind::none);
  CHECK(mob::files::kind_of("thumbs.db") == kind::none);
  CHECK(mob::files::kind_of("C0001M01.XML") == kind::none);
  CHECK(mob::files::kind_of("DJI_0001.SRT") == kind::none);
  CHECK(mob::files::kind_of("settings.xml") == kind::other);
  const std::vector<dw::serve::list_entry> listing{{"b.jpg", 1, 2, false},     {".mediaviewer", 0, 0, true},
                                                   {"Sub", 0, 0, true},        {"x.txt", 1, 1, false},
                                                   {".a.jpg", 1, 1, false},    {"b.jpg.xmp", 1, 1, false}};
  const auto out = mob::files::shown(listing);
  REQUIRE(out.size() == 3);
  CHECK((out[0].name == "b.jpg" && out[0].k == kind::photo && !out[0].dir));
  CHECK((out[1].name == "Sub" && out[1].dir));
  CHECK((out[2].name == "x.txt" && out[2].k == kind::other && !out[2].dir));
}

namespace {

// A clip as its boxes, with the media's bytes never made: reads inside `mdat` give zeros.
struct sparse_clip {
  std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> parts;
  std::uint64_t size = 0;
  std::uint64_t bytes_read = 0;
  int reads = 0;

  static void put32(std::vector<std::uint8_t>& b, std::uint64_t v) {
    for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<std::uint8_t>(v >> s));
  }
  static void put64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    put32(b, v >> 32);
    put32(b, v & 0xffffffffu);
  }
  void add(std::vector<std::uint8_t> bytes) {
    parts.emplace_back(size, bytes);
    size += bytes.size();
  }
  void box(std::string_view type, std::vector<std::uint8_t> body) {
    std::vector<std::uint8_t> b;
    put32(b, body.size() + 8);
    b.insert(b.end(), type.begin(), type.end());
    b.insert(b.end(), body.begin(), body.end());
    add(std::move(b));
  }
  // A media box of `length` bytes of body, only its header stored; `large`: a 64-bit size.
  void mdat(std::uint64_t length, bool large = false) {
    std::vector<std::uint8_t> b;
    put32(b, large ? 1 : length + 8);
    b.insert(b.end(), {'m', 'd', 'a', 't'});
    if (large) put64(b, length + 16);
    add(std::move(b));
    size += length;
  }
  // moov holding an mvhd whose creation time is `t` (seconds since 1904); `trak_first`: after a udta.
  void moov(std::uint64_t t, int version = 0, bool trak_first = false) {
    std::vector<std::uint8_t> mvhd{static_cast<std::uint8_t>(version), 0, 0, 0};
    if (version == 1) put64(mvhd, t); else put32(mvhd, t);
    mvhd.resize(mvhd.size() + 80, 0);
    std::vector<std::uint8_t> body;
    if (trak_first) {  // a child before mvhd, larger than one read's worth
      put32(body, 8 + 200);
      body.insert(body.end(), {'u', 'd', 't', 'a'});
      body.resize(body.size() + 200, 0);
    }
    put32(body, mvhd.size() + 8);
    body.insert(body.end(), {'m', 'v', 'h', 'd'});
    body.insert(body.end(), mvhd.begin(), mvhd.end());
    box("moov", std::move(body));
  }
  mob::files::range_reader reader() {
    return [this](std::uint64_t at, std::size_t length) {
      ++reads;
      std::vector<std::uint8_t> out;
      for (std::uint64_t i = at; i < std::min(size, at + length); ++i) {
        std::uint8_t v = 0;
        for (const auto& [start, bytes] : parts) {
          if (i >= start && i < start + bytes.size()) v = bytes[static_cast<std::size_t>(i - start)];
        }
        out.push_back(v);
      }
      bytes_read += out.size();
      return out;
    };
  }
};

constexpr std::uint64_t k1904 = 2082844800;  // 1970-01-01 in mvhd's seconds
const std::vector<std::uint8_t> kFtyp{'q', 't', ' ', ' ', 0, 0, 0, 0, 'q', 't', ' ', ' '};

}  // namespace

TEST_CASE("file mode: a clip's capture time is its mvhd's, read without the media", "[mobile-files]") {
  const std::int64_t taken = 1'763'127'942;  // 2025-11-14 13:45:42 UTC
  SECTION("moov after 2 GB of media, as an iPhone or a camera writes it") {
    sparse_clip c;
    c.box("ftyp", kFtyp);
    c.box("wide", {});
    c.mdat(2'000'000'000ull);
    c.moov(taken + k1904);
    const auto got = mob::files::clip_taken(c.size, c.reader());
    REQUIRE(got);
    CHECK(*got == taken);
    CHECK(c.reads <= 2);  // the headers up to mdat in one, moov's in another
    CHECK(c.bytes_read < 1024);
  }
  SECTION("moov first (fast start), version 1, and a 64-bit media size") {
    sparse_clip first;
    first.box("ftyp", kFtyp);
    first.moov(taken + k1904, 1);
    first.mdat(10'000);
    CHECK(mob::files::clip_taken(first.size, first.reader()) == taken);

    sparse_clip large;
    large.box("ftyp", kFtyp);
    large.mdat(5'000'000'000ull, true);
    large.moov(taken + k1904);
    CHECK(mob::files::clip_taken(large.size, large.reader()) == taken);
  }
  SECTION("mvhd after another child of moov") {
    sparse_clip c;
    c.box("ftyp", kFtyp);
    c.mdat(1000);
    c.moov(taken + k1904, 0, true);
    CHECK(mob::files::clip_taken(c.size, c.reader()) == taken);
  }
  SECTION("no time: a zero mvhd, no moov, not an MP4, a cut-off file, a failed read") {
    sparse_clip zero;
    zero.box("ftyp", kFtyp);
    zero.moov(0);
    CHECK_FALSE(mob::files::clip_taken(zero.size, zero.reader()));

    sparse_clip none;
    none.box("ftyp", kFtyp);
    none.mdat(1000);
    CHECK_FALSE(mob::files::clip_taken(none.size, none.reader()));

    sparse_clip jpeg;
    jpeg.add({0xff, 0xd8, 0xff, 0xe1, 0x00, 0x10, 'E', 'x', 'i', 'f', 0, 0, 0, 0, 0, 0});
    CHECK_FALSE(mob::files::clip_taken(jpeg.size, jpeg.reader()));

    sparse_clip cut;
    cut.box("ftyp", kFtyp);
    cut.mdat(1000);
    cut.moov(taken + k1904);
    CHECK_FALSE(mob::files::clip_taken(cut.size - 200, cut.reader()));  // moov runs past the end

    sparse_clip whole;
    whole.box("ftyp", kFtyp);
    whole.moov(taken + k1904);
    CHECK_FALSE(mob::files::clip_taken(whole.size, [](std::uint64_t, std::size_t) { return std::vector<std::uint8_t>{}; }));
  }
}

TEST_CASE("file mode: the fields are the desktop's, in its why-order", "[mobile-files]") {
  using mob::files::tag;
  CHECK(mob::files::camera_line("Canon", "Canon EOS R5") == "Canon EOS R5");
  CHECK(mob::files::camera_line("NIKON CORPORATION", "NIKON Z 6") == "NIKON CORPORATION NIKON Z 6");
  CHECK(mob::files::camera_line("Apple ", "iPhone 15 Pro ") == "Apple iPhone 15 Pro");
  CHECK(mob::files::camera_line("", "X100V") == "X100V");
  CHECK(mob::files::camera_line("FUJIFILM", "") == "FUJIFILM");

  const std::vector<tag> tags{{"Exif.Image.Make", "Canon"},
                              {"Exif.Image.Software", "Adobe Lightroom"},
                              {"Xmp.dc.title", "Lisbon at dusk"},
                              {"Iptc.Application2.Caption", "Tram 28 by the cathedral"},
                              {"Xmp.dc.subject", "Portugal, trams, Canon"},
                              {"Iptc.Application2.Keywords", "Alfama"},
                              {"Exif.Image.Artist", "Ana Sá"},
                              {"Exif.Image.ImageDescription", "OLYMPUS DIGITAL CAMERA"}};
  const auto fields = mob::files::fields_of("Canon", "Canon EOS R5", "RF24-70mm F2.8 L IS USM", "", tags);
  // "Canon" (the make, and the keyword) is already inside the camera line, and the placeholder
  // makes no field.
  const std::vector<std::string> want{"Canon EOS R5", "RF24-70mm F2.8 L IS USM", "Adobe Lightroom", "Lisbon at dusk",
                                      "Tram 28 by the cathedral", "Portugal", "trams", "Alfama", "Ana Sá"};
  CHECK(fields == want);
}

TEST_CASE("file mode: names then tags, case- and accent-insensitive, with the why", "[mobile-files]") {
  mob::files::index idx;
  idx.set_names({"IMG_0001.JPG", "Crème brûlée.jpg", "r5-test.jpg", "IMG_0002.JPG", "IMG_0003.HEIC"});
  const std::vector<std::string> canon{"Canon EOS R5", "Ana Sá"};
  const std::vector<std::string> iphone{"Apple iPhone 15 Pro", "Portugália"};
  const std::vector<std::string> chatgpt{"ChatGPT"};
  idx.set_fields(0, canon);
  idx.set_fields(2, canon);
  idx.set_fields(3, iphone);
  idx.set_fields(4, chatgpt);
  idx.set_fields(99, chatgpt);  // a listing replaced meanwhile: ignored
  CHECK(idx.count() == 5);
  CHECK(idx.tagged() == 4);

  // A name match first (no why), then a tag match on a file not already matched by name.
  CHECK(hits_of(idx.match("R5")) == hit_list{{2, ""}, {0, "Canon EOS R5"}});
  CHECK(hits_of(idx.match("CREME BRULEE")) == hit_list{{1, ""}});
  CHECK(hits_of(idx.match("  crème ")) == hit_list{{1, ""}});
  CHECK(hits_of(idx.match("portugalia")) == hit_list{{3, "Portugália"}});
  CHECK(hits_of(idx.match("PORTUGÁLIA")) == hit_list{{3, "Portugália"}});
  // Every word must be found; the why is the field the first word matched in.
  CHECK(hits_of(idx.match("sa canon")) == hit_list{{0, "Ana Sá"}, {2, "Ana Sá"}});
  CHECK(hits_of(idx.match("canon iphone")).empty());
  CHECK(hits_of(idx.match("chatgpt")) == hit_list{{4, "ChatGPT"}});
  // One folded letter matches names only: as a tag it would light up every camera make.
  CHECK(hits_of(idx.match("c")) == hit_list{{1, ""}, {4, ""}});
  CHECK(idx.match("   ").empty());
  idx.set_names({"a.jpg"});
  CHECK(idx.tagged() == 0);
  CHECK(idx.match("canon").empty());
}

TEST_CASE("file mode: the fields and the index through the C ABI", "[mobile-files]") {
  const mv_file_tag tags[] = {{"Xmp.dc.subject", "Lisboa, Tram"}, {"Exif.Image.Software", nullptr}};
  std::vector<std::string> fields;
  REQUIRE(mv_files_fields("SONY", "ILCE-7M4", nullptr, "a comment", tags, 2,
                          [](void* ctx, const char* t) { static_cast<std::vector<std::string>*>(ctx)->push_back(t); },
                          &fields) == MV_LINK_OK);
  CHECK(fields == std::vector<std::string>{"SONY ILCE-7M4", "a comment", "Lisboa", "Tram"});

  mv_file_index* idx = mv_file_index_new();
  REQUIRE(idx);
  const char* names[] = {"DSC0001.ARW", "DSC0002.ARW"};
  REQUIRE(mv_file_index_names(idx, names, 2) == MV_LINK_OK);
  const char* f[] = {"SONY ILCE-7M4", "Lisboa"};
  REQUIRE(mv_file_index_fields(idx, 1, f, 2) == MV_LINK_OK);
  std::size_t tagged = 0, count = 0;
  REQUIRE(mv_file_index_counts(idx, &tagged, &count) == MV_LINK_OK);
  CHECK((tagged == 1 && count == 2));
  hit_list got;
  REQUIRE(mv_file_index_match(idx, "lisbóa", [](void* ctx, size_t i, const char* why) {
            static_cast<hit_list*>(ctx)->emplace_back(i, why ? why : "");
          }, &got) == MV_LINK_OK);
  CHECK(got == hit_list{{1, "Lisboa"}});
  mv_file_index_free(idx);
}

namespace {

// A NAS in memory: two named folders, files by "root/rel", and a read that fails as told.
class scripted_remote final : public mob::remote_file {
 public:
  std::map<std::string, std::string> files;
  std::map<std::string, mv::status> failing;  // "root/rel" -> the read's error

  mv::result<std::vector<dw::serve::root_info>> roots() override {
    return std::vector<dw::serve::root_info>{{"a1", "Photos"}, {"c2", "Catalogue"}};
  }
  mv::result<std::vector<dw::serve::list_entry>> list(const std::string&, const std::string&) override {
    return mv::err(mv::status::not_found);
  }
  mv::result<dw::serve::stat_info> stat(const std::string&, const std::string&) override {
    return mv::err(mv::status::not_found);
  }
  mv::expected read_range(const std::string& root, const std::string& rel, std::uint64_t at, std::uint64_t length,
                          const mob::byte_sink& sink, const mob::cancel_flag*, bool) override {
    const std::string key = root + "/" + rel;
    if (auto f = failing.find(key); f != failing.end()) return mv::err(f->second);
    auto it = files.find(key);
    if (it == files.end()) return mv::err(mv::status::not_found);
    const std::string& text = it->second;
    if (at >= text.size()) return {};
    const auto n = std::min<std::uint64_t>(length, text.size() - at);
    if (!sink(at, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()) + at, n))) {
      return mv::err(mv::status::cancelled);
    }
    return {};
  }
};

}  // namespace

TEST_CASE("file mode is never a guess: a folder that did not answer is unreachable", "[mobile-files]") {
  REQUIRE(sodium_init() >= 0);
  scratch dir;
  mob::sync_config cfg;
  cfg.library_dir = (dir.root / "phone").string();
  cfg.library_id = "lib-1";
  scripted_remote nas;
  nas.files["c2/library.json"] = "{\"format\":1,\"library_id\":\"lib-1\"}";
  SECTION("every folder answered, none has a catalogue: file mode") {
    const auto plan = mob::check_catalogue(nas, cfg);
    CHECK(plan.outcome == mob::sync_outcome::no_catalogue);
    CHECK(plan.library_root == "c2");
  }
  SECTION("one folder's current.json read timed out: unreachable, ask again later") {
    nas.failing["a1/current.json"] = mv::status::timeout;
    CHECK(mob::check_catalogue(nas, cfg).outcome == mob::sync_outcome::unreachable);
  }
  SECTION("the link dropped on the catalogue's own folder: unreachable") {
    nas.failing["c2/current.json"] = mv::status::io;
    CHECK(mob::check_catalogue(nas, cfg).outcome == mob::sync_outcome::unreachable);
  }
  SECTION("a current.json that is not one: refused") {
    nas.files["c2/current.json"] = "not signed";
    CHECK(mob::check_catalogue(nas, cfg).outcome == mob::sync_outcome::rejected);
  }
}

TEST_CASE("link: where a catalogue folder may be when no service folder has its share's name", "[mobile-link]") {
  namespace mf = mv::mobile::files;
  const std::vector<mf::served_root> roots{{"a", "FamilyNas"}, {"b", "Media"}};
  const auto got = mf::places_for("photo", "Media/1.Hill Photos", roots);
  REQUIRE(got.size() >= 3);
  // A folder named in the share's path comes first: "Media" holds "1.Hill Photos".
  CHECK(got[0] == mf::place{"b", "1.Hill Photos"});
  // Then each folder as the share itself, deeper in it, or holding it.
  CHECK(std::find(got.begin(), got.end(), mf::place{"a", "Media/1.Hill Photos"}) != got.end());
  CHECK(std::find(got.begin(), got.end(), mf::place{"a", "photo/Media/1.Hill Photos"}) != got.end());
  CHECK(std::find(got.begin(), got.end(), mf::place{"a", ""}) != got.end());
  // The share's own label stays first when there is one.
  const std::vector<mf::served_root> named{{"x", "Other"}, {"y", "photo"}};
  CHECK(mf::places_for("photo", "Media", named)[0] == mf::place{"y", "Media"});
  // No duplicates.
  const auto top = mf::places_for("photo", "", roots);
  for (std::size_t i = 0; i < top.size(); ++i) {
    for (std::size_t j = i + 1; j < top.size(); ++j) CHECK_FALSE(top[i] == top[j]);
  }
}

TEST_CASE("link: change ops pass through to the service, never replacing", "[mobile-link]") {
  rig r(1024);
  r.pair_now();
  mob::link_session s(r.config());
  mob::route_report rep;
  REQUIRE(s.connect(rep));
  auto changes = s.changes_files();
  REQUIRE(changes);
  CHECK(*changes);  // asked for kChangeOps, and this service has them

  const std::string root = "a1a1a1a1a1a1a1a1";
  serve::client::change_refused why;
  auto made = s.make_folder(root, "Trips/2026", &why);
  REQUIRE(made);
  CHECK(fs::is_directory(r.photos / "Trips" / "2026"));

  const std::string bytes(5000, 'x');
  const std::string hash =
      mv::io::hash_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()))
          .hex();
  const serve::client::read_fn read = [&bytes](std::uint64_t at, std::span<std::uint8_t> into) -> mv::result<std::size_t> {
    if (at >= bytes.size()) return std::size_t{0};
    const std::size_t n = std::min<std::size_t>(into.size(), bytes.size() - static_cast<std::size_t>(at));
    std::memcpy(into.data(), bytes.data() + at, n);
    return n;
  };
  auto added = s.add(root, "Trips/2026/a.jpg", bytes.size(), hash, 0, read, {}, nullptr, &why);
  REQUIRE(added);
  CHECK(added->rel == "Trips/2026/a.jpg");
  CHECK(fs::file_size(r.photos / "Trips" / "2026" / "a.jpg") == bytes.size());

  // A taken destination is refused, typed, and nothing is replaced.
  REQUIRE(s.make_folder(root, "Other", &why));
  auto other = s.add(root, "Other/a.jpg", bytes.size(), hash, 0, read, {}, nullptr, &why);
  REQUIRE(other);
  auto clash = s.move(root, "Trips/2026/a.jpg", root, "Other/a.jpg", &why);
  CHECK_FALSE(clash);
  CHECK(why.why == serve::client::change_why::exists);

  auto moved = s.move(root, "Trips/2026/a.jpg", root, "Other/b.jpg", &why);
  REQUIRE(moved);
  CHECK(moved->rel == "Other/b.jpg");
  CHECK(fs::exists(r.photos / "Other" / "b.jpg"));
  CHECK_FALSE(fs::exists(r.photos / "Trips" / "2026" / "a.jpg"));

  auto gone = s.remove(root, "Other/b.jpg", &why);
  REQUIRE(gone);
  CHECK_FALSE(fs::exists(r.photos / "Other" / "b.jpg"));  // in the server's trash, not listed
}
