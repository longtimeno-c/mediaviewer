// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/mobile.md §7.2, §7.4, §7.5 over loopback: claiming the service,
// single-use pairing codes, revoking on both sides, the nearby service.
// Filter with "[phone-pairing]". Nothing here goes beyond ::1.
#include <sodium.h>

#include "driftwire_fixture.h"
#include "tunnel_fixture.h"
#include "addons/vpn/tunnel.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <random>
#include <thread>
#include <tuple>
#include <cstdio>
#include <chrono>
#include <ctime>
#include <string>
#include <vector>

#include "core/json.h"

#include "wire/advert.h"
#include "catalogue/catalog_chain.h"
#include "catalogue/publisher.h"
#include "core/json.h"
#include "addons/phone/desk.h"
#include "addons/phone/link.h"
#include "wire/grants.h"
#include "wire/known.h"
#include "wire/lock_pin.h"
#include "wire/pair_check.h"
#include "wire/serve.h"
#include "wire/serve_client.h"
#include "wire/device_shares.h"
#include "wire/share_users.h"
#include "io/content_hash.h"

#if defined(__APPLE__)
#include <dns_sd.h>
#include <poll.h>
#endif

namespace serve = mv::driftwire::serve;
namespace known = mv::driftwire::known;
namespace desk = mv::driftwire::desk;
namespace fs = std::filesystem;
using key32 = std::array<std::uint8_t, 32>;

namespace {

key32 random_key() {
  key32 k;
  randombytes_buf(k.data(), k.size());
  return k;
}

std::chrono::steady_clock::time_point soon() { return std::chrono::steady_clock::now() + std::chrono::seconds(25); }

key32 public_of(const key32& priv) {
  key32 pub;
  crypto_scalarmult_base(pub.data(), priv.data());
  return pub;
}

void put_file(const fs::path& p, std::string_view text) {
  fs::create_directories(p.parent_path());
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

// A folder of files, as `driftwire serve` keeps; a secrets::store for the desktop too.
std::unique_ptr<sp::secrets::store> folder_store(const fs::path& p) {
  REQUIRE(sp::secrets::owner_only_folder(utf8(p)));
  auto s = sp::secrets::file_store(utf8(p));
  REQUIRE(s);
  return s;
}

struct nas {
  scratch_dir dir{"phone_pairing"};
  fs::path share = dir.root() / "share";
  std::unique_ptr<sp::secrets::store> store = folder_store(dir.root() / "nas-secrets");
  key32 identity{}, access{};
  std::atomic<bool> own{true};
  std::atomic<std::int64_t> fake_now{0};  // unix seconds the service sees (0: the clock)
  std::atomic<std::int64_t> steady_skew_s{0};  // added to the service's steady clock
  int answer_gap_ms = 0;
  // The trash's automatic emptying (#834): the setting it starts with, and how often it looks.
  std::int64_t trash_days = 0;
  int trash_check_ms = 0;
  std::vector<serve::config> saved;
  std::mutex saved_m;
  std::unique_ptr<serve::server> srv;

  // `real_network`: the service decides what its own network is, as it does
  // on a NAS or a PC (loopback is the same machine), instead of the test's switch.
  bool real_network = false;
  // The NAS as a VPN host (`driftwire serve`'s options::vpn): its relay may
  // forward to this loopback site, as the shipped one never would.
  std::uint16_t vpn_site = 0;
  bool vpn = false;
  // What the service gave its VPN relay, before the test's tweak.
  std::mutex vpn_seen_m;
  std::vector<std::uint16_t> vpn_seen_tcp, vpn_seen_udp;
  std::uint16_t vpn_seen_port = 0, vpn_seen_tls_port = 0;  // the ports asked (loopback listens where the OS says)
  explicit nas(bool real = false, bool with_vpn = false, std::uint16_t site = 0)
      : real_network(real), vpn_site(site), vpn(with_vpn) {
    fs::create_directories(share);
    bool made = false;
    REQUIRE(serve::set_up(*store, identity, access, made));
    start();
  }
  void start() {
    serve::server::options o;
    o.cfg.port = 0;
    o.cfg.name = "Test NAS";
    o.cfg.roots = {{"a1a1a1a1a1a1a1a1", "Photos", utf8(share)}};
    o.store = store.get();
    o.loopback_only = true;
    o.per_minute = 100000;
    o.claimable = true;
    o.vpn = vpn;
    if (vpn_site != 0) {
      o.vpn_tweak = [this, site = vpn_site](mv::driftwire::relay::server::options& ro) {
        {
          std::lock_guard g(vpn_seen_m);
          vpn_seen_tcp = ro.forward_ports;
          vpn_seen_udp = ro.forward_udp_ports;
          vpn_seen_port = ro.port;
          vpn_seen_tls_port = ro.tls_port;
        }
        ro.forward_ports = {site};
        ro.forward_private = true;
      };
    }
    if (!real_network) o.own_network = [this](const sp::net::address&) { return own.load(); };
    o.now_unix = [this] {
      const auto t = fake_now.load();
      return t != 0 ? t : static_cast<std::int64_t>(std::time(nullptr));
    };
    o.now_steady = [this] { return std::chrono::steady_clock::now() + std::chrono::seconds(steady_skew_s.load()); };
    o.min_answer_gap_ms = answer_gap_ms;
    o.cfg.trash_days = trash_days;
    o.trash_check_ms = trash_check_ms;
    o.save_config = [this](const serve::config& c) {
      std::lock_guard lock(saved_m);
      saved.push_back(c);
      return true;
    };
    auto s = serve::server::start(o);
    REQUIRE(s);
    srv = std::move(*s);
  }
  std::string local() const { return "[::1]:" + std::to_string(srv->port()); }
  std::shared_ptr<sp::link> connect() const {
    auto l = sp::net::connect({"::1", srv->port()}, 3000);
    REQUIRE(l);
    return std::shared_ptr<sp::link>(std::move(*l));
  }
  // A phone's connection: `code` redeemed if given.
  mv::result<std::unique_ptr<serve::client>> phone(const key32& device, const std::string& code = {},
                                                   serve::refusal* why = nullptr, const std::string& name = "iPhone") const {
    serve::client::options o;
    o.access_key = access;
    o.device_key = device;
    o.service_key = identity;
    o.id = "bbbbbbbbbbbbbbbb";
    o.name = "phone";
    o.pair_code = code;
    o.device_name = name;
    return serve::client::open(connect(), o, why);
  }
  bool has_device(const key32& device) const {
    const auto list = known::load(*store);
    const key32 pub = public_of(device);
    return std::any_of(list.begin(), list.end(), [&](const known::device& d) { return d.key == pub; });
  }
};

struct desktop {
  scratch_dir dir{"phone_desk"};
  std::unique_ptr<sp::secrets::store> store = folder_store(dir.root() / "secrets");
  std::unique_ptr<desk::desk> d;
  explicit desktop(std::string name = "Studio Mac") {
    desk::desk::options o;
    o.store = store.get();
    o.device_name = std::move(name);
    o.nearby_loopback = true;
    o.advertise = false;
    o.own_network = [](const sp::net::address&) { return true; };
    // The owner's passphrase at the cheapest cost, so the tests stay quick.
    o.pass_ops = o.floor_ops = mv::driftwire::serve::owner::kMinOps;
    o.pass_mem = o.floor_mem = mv::driftwire::serve::owner::kMinMem;
    d = std::make_unique<desk::desk>(std::move(o));
  }
};

std::string read_whole(serve::client& c, const std::string& root, const std::string& rel, std::uint64_t at = 0) {
  auto s = c.read_range(root, rel, at, UINT64_MAX);
  REQUIRE(s);
  std::string out;
  for (;;) {
    auto n = (*s)->next(8000);
    REQUIRE(n);
    if (!*n) return out;
    out.append(reinterpret_cast<const char*>((*n)->bytes.data()), (*n)->bytes.size());
  }
}

}  // namespace

// ---- claiming -------------------------------------------------------------------------------

TEST_CASE("phone pairing: a desktop that can write the share claims the service", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), "nas.example.com:7878"));
  const auto s = mac.d->service();
  REQUIRE(s);
  CHECK(s->access_key == n.access);
  CHECK(s->identity == n.identity);
  CHECK(s->local == n.local());
  CHECK(s->public_name == "nas.example.com:7878");
  // The token is gone from the share.
  CHECK_FALSE(fs::exists(n.share / serve::kClaimTokenFile));
  // The catalogue became a named folder, written before it took effect.
  const auto roots = n.srv->roots();
  REQUIRE(roots.size() == 2);
  CHECK(roots[1].label == serve::kCatalogueLabel);
  // Compared as paths: the claim joins with "/", and on Windows fs::path takes either separator.
  const auto& claimed = roots[1].path;
  CHECK(fs::path(std::u8string(claimed.begin(), claimed.end())) == n.share / serve::kCatalogueFolder);
  std::lock_guard lock(n.saved_m);
  REQUIRE(n.saved.size() == 1);
  CHECK(n.saved[0].roots.size() == 2);
}

TEST_CASE("phone pairing: a desktop on the same computer claims the service over loopback", "[phone-pairing]") {
  // Self-hosting (docs/plans/self-hosted.md): the service and the desktop on
  // one PC. The service's own rule for its network, not the test's, admits it.
  nas n(true);
  desktop pc("Home PC");
  REQUIRE(pc.d->claim(utf8(n.share), n.local(), "home.duckdns.org:7878"));
  const auto s = pc.d->service();
  REQUIRE(s);
  CHECK(s->identity == n.identity);
  CHECK(n.store->exists(serve::kOwnerName));
}

TEST_CASE("phone pairing: addresses set after pairing reach the service and every paired phone's caps", "[phone-pairing]") {
  // The owner pairs a phone at home, then adds a DuckDNS name: the service learns it from the
  // desktop and tells the phone at its next connect, so it never has to pair again.
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  auto p = mac.d->start_pairing();
  REQUIRE(p);
  const key32 device = random_key();
  {
    auto phone = n.phone(device, p->code);
    REQUIRE(phone);
    // The desktop's first session told the service its LAN address; no public name yet.
    CHECK((*phone)->caps().local == n.local());
    CHECK((*phone)->caps().public_name.empty());
  }
  REQUIRE(mac.d->set_public_name("home.duckdns.org:7878"));
  {
    std::lock_guard lock(n.saved_m);
    REQUIRE_FALSE(n.saved.empty());
    CHECK(n.saved.back().public_name == "home.duckdns.org:7878");  // into serve.json
    CHECK(n.saved.back().local == n.local());
    CHECK(n.saved.back().roots.size() == 2);  // the folders untouched
  }
  auto again = n.phone(device);
  REQUIRE(again);
  CHECK((*again)->caps().public_name == "home.duckdns.org:7878");
  CHECK((*again)->caps().local == n.local());
}

TEST_CASE("phone pairing: a service is claimed once", "[phone-pairing]") {
  nas n;
  desktop first, second("Other Mac");
  REQUIRE(first.d->claim(utf8(n.share), n.local(), ""));
  const auto owner = n.store->get(serve::kOwnerName);
  REQUIRE(owner);
  const auto again = second.d->claim(utf8(n.share), n.local(), "");
  REQUIRE_FALSE(again);
  CHECK(again.error() == mv::status::permission_denied);
  CHECK_FALSE(second.d->service());
  CHECK(n.store->get(serve::kOwnerName) == owner);
  CHECK_FALSE(fs::exists(n.share / serve::kClaimTokenFile));
  // And the first still administers it.
  CHECK(first.d->refresh_devices());
}

TEST_CASE("phone pairing: a claim from outside its own network gets nothing", "[phone-pairing]") {
  nas n;
  n.own = false;
  desktop mac;
  const auto r = mac.d->claim(utf8(n.share), n.local(), "");
  REQUIRE_FALSE(r);
  CHECK(r.error() == mv::status::permission_denied);
  CHECK_FALSE(n.store->exists(serve::kOwnerName));
  CHECK_FALSE(fs::exists(n.share / serve::kClaimTokenFile));
  CHECK(n.srv->stats().sessions == 0);
  // From inside, the same desktop can.
  n.own = true;
  CHECK(mac.d->claim(utf8(n.share), n.local(), ""));
}

TEST_CASE("phone pairing: a claim needs the token that is on the share", "[phone-pairing]") {
  nas n;
  const std::string token(64, 'c');
  // A claimant that cannot write the share: nothing is there for its key.
  // Writing the share's answer: what the desktop does with the service's nonce.
  const auto write_proof = [&](std::string_view nonce) {
    put_file(n.share / serve::kClaimProofFile, nonce);
    return true;
  };
  auto no_file = serve::claim(n.connect(), serve::claim_key(token), random_key(), "Thief", write_proof, soon());
  CHECK_FALSE(no_file);
  CHECK_FALSE(n.store->exists(serve::kOwnerName));
  // The right file, a wrong token.
  put_file(n.share / serve::kClaimTokenFile, token);
  auto wrong = serve::claim(n.connect(), serve::claim_key(std::string(64, 'd')), random_key(), "Thief", write_proof, soon());
  CHECK_FALSE(wrong);
  CHECK_FALSE(n.store->exists(serve::kOwnerName));
  // And what the file says, works.
  const key32 device = random_key();
  // Someone who can read the share but not write it: holds the token, cannot answer.
  auto reader = serve::claim(n.connect(), serve::claim_key(token), random_key(), "Reader",
                             [](std::string_view) { return true; }, soon());
  CHECK_FALSE(reader);
  CHECK_FALSE(n.store->exists(serve::kOwnerName));
  // An answer that is not the nonce asked for.
  auto stale = serve::claim(n.connect(), serve::claim_key(token), random_key(), "Reader", [&](std::string_view) {
    put_file(n.share / serve::kClaimProofFile, std::string(64, '0'));
    return true;
  }, soon());
  CHECK_FALSE(stale);
  CHECK_FALSE(n.store->exists(serve::kOwnerName));
  auto right = serve::claim(n.connect(), serve::claim_key(token), device, "Mac", write_proof, soon());
  REQUIRE(right);
  CHECK(right->access_key == n.access);
  CHECK(right->identity == n.identity);
  auto owner = n.store->get(serve::kOwnerName);
  REQUIRE(owner);
  const key32 pub = public_of(device);
  CHECK(std::equal(owner->begin(), owner->end(), pub.begin(), pub.end()));
}

TEST_CASE("phone pairing: a service the desktop never reaches is a plain failure", "[phone-pairing]") {
  scratch_dir share{"phone_share"};
  desktop mac;
  const auto r = mac.d->claim(utf8(share.root()), "127.0.0.1:1", "");
  REQUIRE_FALSE(r);
  CHECK(r.error() == mv::status::io);
  CHECK_FALSE(fs::exists(share.root() / serve::kClaimTokenFile));
}

// ---- the owner's passphrase (docs/plans/nas-owner-and-guests.md §3) ---------------------

namespace owner = mv::driftwire::serve::owner;

constexpr const char* kPass = "a long owner passphrase";

// What a desktop that can take the passphrase step hands claim(): the
// passphrase it was given, at the cheapest cost the tests allow.
serve::claim_passphrase with_passphrase(std::string pass, bool set_if_none = true) {
  serve::claim_passphrase p;
  p.sign = [pass](const owner::salt_t& salt, std::uint64_t ops, std::uint64_t mem) { return owner::derive(pass, salt, ops, mem); };
  p.min_ops = owner::kMinOps;
  p.min_mem = owner::kMinMem;
  if (set_if_none) p.set = owner::make(pass, 0, owner::kMinOps, owner::kMinMem);
  return p;
}

// `driftwire serve init` with a passphrase: the verifier in the NAS's store.
void init_passphrase(nas& n, const std::string& pass = kPass) {
  const auto v = owner::make(pass, 1, owner::kMinOps, owner::kMinMem);
  REQUIRE(v);
  REQUIRE(owner::save(*n.store, *v));
}

struct claimer {
  nas& n;
  std::string token = std::string(64, 'e');
  key32 device = random_key();
  explicit claimer(nas& in) : n(in) {}
  mv::result<serve::claim_answer> claim(const serve::claim_passphrase* pass, std::string* why = nullptr,
                                       const key32* as = nullptr) {
    put_file(n.share / serve::kClaimTokenFile, token);
    return serve::claim(n.connect(), serve::claim_key(token), as ? *as : device, "Mac",
                        [&](std::string_view nonce) {
                          put_file(n.share / serve::kClaimProofFile, nonce);
                          return true;
                        },
                        soon(), pass, why);
  }
  mv::result<std::unique_ptr<serve::client>> session() {
    serve::client::options o;
    o.access_key = n.access;
    o.device_key = device;
    o.service_key = n.identity;
    o.id = "aaaaaaaaaaaaaaaa";
    o.ops = serve::kAllOps | serve::kAdminOp;
    return serve::client::open(n.connect(), o);
  }
};

std::string why_in(const std::string& json) {
  const auto doc = mv::json::parse(json, 2);
  const std::string* w = doc ? doc->str("why") : nullptr;
  return w ? *w : std::string();
}

TEST_CASE("phone pairing: a passphrase set at init is needed to claim", "[phone-pairing]") {
  nas n;
  init_passphrase(n);
  claimer m(n);
  // A desktop from before the passphrase: it can write the share, and still gets nothing.
  std::string why;
  auto old = m.claim(nullptr, &why);
  CHECK_FALSE(old);
  CHECK(why == "passphrase");
  CHECK_FALSE(n.store->exists(serve::kOwnerName));
  // A wrong one.
  const auto wrong = with_passphrase("not the passphrase at all");
  auto bad = m.claim(&wrong, &why);
  CHECK_FALSE(bad);
  CHECK(why == "passphrase");
  CHECK_FALSE(n.store->exists(serve::kOwnerName));
  CHECK(n.srv->stats().wrong_passphrase == 1);
  // The right one.
  const auto right = with_passphrase(kPass);
  auto ok = m.claim(&right, &why);
  REQUIRE(ok);
  CHECK(ok->access_key == n.access);
  CHECK(n.store->exists(serve::kOwnerName));
  // init's passphrase is kept; the claim did not choose another.
  owner::verifier v;
  REQUIRE(owner::load(*n.store, v) == owner::stored::set);
  CHECK(v.set == 1);
  // The owner's session says what this service can do; the passphrase is set.
  auto s = m.session();
  REQUIRE(s);
  CHECK((*s)->caps().passphrase == "set");
  CHECK(std::find((*s)->caps().features.begin(), (*s)->caps().features.end(), serve::kFeaturePassphrase) !=
        (*s)->caps().features.end());
}

TEST_CASE("phone pairing: a claim with none set chooses it, and only a public key is kept", "[phone-pairing]") {
  nas n;
  claimer m(n);
  // A claim that can take the step but brings nothing to set fails, and claims nothing.
  const auto empty = with_passphrase(kPass, false);
  std::string why;
  CHECK_FALSE(m.claim(&empty, &why));
  CHECK(why == "no-passphrase");
  CHECK_FALSE(n.store->exists(serve::kOwnerName));

  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass, &why));
  owner::verifier v;
  REQUIRE(owner::load(*n.store, v) == owner::stored::set);
  CHECK(v.pk == pass.set->pk);
  // Nothing in the store is the passphrase or the key that answers for it.
  const auto signer = owner::derive(kPass, v.salt, v.ops, v.mem);
  REQUIRE(signer);
  for (const auto& e : fs::directory_iterator(n.dir.root() / "nas-secrets")) {
    std::ifstream f(e.path(), std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(bytes.find(kPass) == std::string::npos);
    CHECK(bytes.find(std::string(reinterpret_cast<const char*>(signer->sk.data()), 32)) == std::string::npos);
    CHECK(bytes.find(mv::driftwire::key_hex([&] {
      key32 seed;
      std::memcpy(seed.data(), signer->sk.data(), 32);
      return seed;
    }())) == std::string::npos);
  }
  // A claim again from the owner (its answer lost) needs it now, and is counted on the owner's counter.
  const auto wrong = with_passphrase("another long passphrase", false);
  CHECK_FALSE(m.claim(&wrong, &why));
  CHECK(why == "passphrase");
  const auto l = owner::load_lockout(*n.store, std::time(nullptr));
  CHECK(l.owner.misses == 1);
  CHECK(l.claim.misses == 0);
  auto again = m.claim(&pass, &why);
  REQUIRE(again);
  CHECK(again->passphrase_step);
  CHECK(owner::load_lockout(*n.store, std::time(nullptr)).owner.misses == 0);
}

TEST_CASE("phone pairing: an older desktop claims a NAS with none, and the owner sets one later", "[phone-pairing]") {
  nas n;
  claimer m(n);
  REQUIRE(m.claim(nullptr));
  owner::verifier v;
  CHECK(owner::load(*n.store, v) == owner::stored::none);
  auto s = m.session();
  REQUIRE(s);
  CHECK((*s)->caps().passphrase == "none");
  // With none set, the owner's key is enough for everything, as before (call C4).
  CHECK((*s)->admin("{\"do\":\"pair_code\",\"code\":\"" + std::string(32, 'a') + "\",\"ttl_ms\":60000}"));
  // The first passphrase needs only the device key.
  const auto made = owner::make(kPass, 0, owner::kMinOps, owner::kMinMem);
  REQUIRE(made);
  const auto set_request = [](const owner::verifier& x) {
    mv::json::writer w;
    w.begin_object().key("do").string("set_passphrase").key("set").begin_object();
    std::string salt(owner::kSaltBytes * 2, '0');
    sodium_bin2hex(salt.data(), salt.size() + 1, x.salt.data(), x.salt.size());
    w.key("salt").string(salt);
    w.key("ops").integer(static_cast<std::int64_t>(x.ops)).key("mem").integer(static_cast<std::int64_t>(x.mem));
    w.key("pk").string(mv::driftwire::key_hex(x.pk));
    w.end_object().end_object();
    return w.take();
  };
  REQUIRE((*s)->admin(set_request(*made)));
  REQUIRE(owner::load(*n.store, v) == owner::stored::set);
  // A second one needs it unlocked: a thief with the Mac cannot replace it.
  const auto other = owner::make("a thief's passphrase", 0, owner::kMinOps, owner::kMinMem);
  REQUIRE(other);
  std::string refusal;
  CHECK_FALSE((*s)->admin(set_request(*other), nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  REQUIRE(owner::load(*n.store, v) == owner::stored::set);
  CHECK(v.pk == made->pk);
  // A claim from an older desktop is refused from now on.
  std::string why;
  CHECK_FALSE(m.claim(nullptr, &why));
  CHECK(why == "passphrase");
}

TEST_CASE("phone pairing: what adds access needs an unlock; what takes it away does not", "[phone-pairing]") {
  nas n;
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  // A phone, paired from the NAS's own command line.
  const key32 phone = random_key();
  REQUIRE(known::save(*n.store, {known::device{"iPhone", public_of(phone), {}, false}}));
  auto s = m.session();
  REQUIRE(s);
  const std::string code_request = "{\"do\":\"pair_code\",\"code\":\"" + std::string(32, 'b') + "\",\"ttl_ms\":60000}";
  std::string refusal;
  for (const std::string& r : {code_request, std::string("{\"do\":\"add_device\",\"name\":\"X\",\"key\":\"") +
                                                 mv::driftwire::key_hex(random_key()) + "\"}",
                               std::string("{\"do\":\"remove_root\",\"id\":\"a1a1a1a1a1a1a1a1\"}"),
                               // Making a folder a backup folder, or raising its limit, adds access too (phone backup).
                               std::string("{\"do\":\"set_backup\",\"id\":\"a1a1a1a1a1a1a1a1\",\"backup\":{\"limit\":1000}}")}) {
    CHECK_FALSE((*s)->admin(r, nullptr, &refusal));
    CHECK(why_in(refusal) == "needs-unlock");
  }
  // Reading and taking away work on the device key alone.
  CHECK((*s)->admin("{\"do\":\"devices\"}"));
  CHECK((*s)->admin("{\"do\":\"pair_cancel\"}"));
  // A phone's backup off takes access away: no unlock. On again adds it: an unlock (B2).
  const std::string phone_hex = mv::driftwire::key_hex(public_of(phone));
  CHECK((*s)->admin("{\"do\":\"grant\",\"key\":\"" + phone_hex + "\",\"backup\":false}"));
  CHECK_FALSE(n.has_device(phone));
  CHECK_FALSE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + phone_hex + "\",\"backup\":true}", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  CHECK((*s)->admin("{\"do\":\"revoke\",\"key\":\"" + mv::driftwire::key_hex(public_of(phone)) + "\"}"));
  CHECK_FALSE(n.has_device(phone));

  // A wrong passphrase does not unlock.
  CHECK_FALSE((*s)->unlock([](const owner::salt_t& salt, std::uint64_t ops, std::uint64_t mem) {
    return owner::derive("the wrong passphrase", salt, ops, mem);
  }, &refusal, owner::kMinOps, owner::kMinMem));
  CHECK(why_in(refusal) == "passphrase");
  // An answer with no challenge before it is refused.
  CHECK_FALSE((*s)->admin("{\"do\":\"unlock\",\"sig\":\"" + std::string(128, '0') + "\"}", nullptr, &refusal));
  CHECK(why_in(refusal) == "no-challenge");
  // The right one does, for this session only.
  auto unlocked = (*s)->unlock(pass.sign, &refusal, owner::kMinOps, owner::kMinMem);
  REQUIRE(unlocked);
  CHECK(unlocked->find("\"unlocked_s\":600") != std::string::npos);
  CHECK((*s)->admin(code_request));
  auto other = m.session();
  REQUIRE(other);
  CHECK_FALSE((*other)->admin(code_request, nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  // Lock ends it; and the ten minutes run out on the service's clock.
  REQUIRE((*s)->admin("{\"do\":\"lock\"}"));
  CHECK_FALSE((*s)->admin(code_request));
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  CHECK((*s)->admin(code_request));
  n.steady_skew_s = owner::kUnlockSeconds + 1;
  CHECK_FALSE((*s)->admin(code_request, nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  // A wall clock set back does not stretch it: the ten minutes are steady time.
  n.steady_skew_s = 0;
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  n.fake_now = std::time(nullptr) - 3600;
  n.steady_skew_s = owner::kUnlockSeconds + 1;
  CHECK_FALSE((*s)->admin(code_request));
  // A passphrase changed on the NAS (the CLI) ends every unlock at once.
  n.fake_now = 0;
  n.steady_skew_s = 0;
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  CHECK((*s)->admin(code_request));
  init_passphrase(n, "the replacement passphrase");
  CHECK_FALSE((*s)->admin(code_request, nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  CHECK(n.srv->stats().unlocks >= 3);
}

TEST_CASE("phone pairing: wrong passphrases lock the owner out, across a restart, until reset", "[phone-pairing]") {
  nas n;
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  const std::int64_t t0 = 2'000'000'000;
  n.fake_now = t0;
  auto s = m.session();
  REQUIRE(s);
  const auto wrong = [](const owner::salt_t& salt, std::uint64_t ops, std::uint64_t mem) {
    return owner::derive("the wrong passphrase", salt, ops, mem);
  };
  std::string refusal;
  for (int i = 0; i < owner::kFreeMisses; ++i) {
    CHECK_FALSE((*s)->unlock(wrong, &refusal, owner::kMinOps, owner::kMinMem));
    CHECK(why_in(refusal) == "passphrase");
  }
  CHECK_FALSE((*s)->unlock(wrong, &refusal, owner::kMinOps, owner::kMinMem));
  CHECK(why_in(refusal) == "locked-out");
  // Locked: even the right one is not checked, and no challenge is given.
  CHECK_FALSE((*s)->unlock(pass.sign, &refusal, owner::kMinOps, owner::kMinMem));
  CHECK(why_in(refusal) == "locked-out");
  CHECK(refusal.find("\"until\":" + std::to_string(t0 + owner::kFirstLockSeconds)) != std::string::npos);
  // A restart does not forget it.
  n.srv->stop();
  n.srv.reset();
  n.start();
  auto again = m.session();
  REQUIRE(again);
  CHECK_FALSE((*again)->unlock(pass.sign, &refusal, owner::kMinOps, owner::kMinMem));
  CHECK(why_in(refusal) == "locked-out");
  // The owner's lock does not stop a claim being counted apart, and vice versa.
  CHECK(owner::load_lockout(*n.store, t0).claim.misses == 0);
  // Past the lock the right one works and clears the count.
  n.fake_now = t0 + owner::kFirstLockSeconds;
  REQUIRE((*again)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  CHECK(owner::load_lockout(*n.store, t0).owner.misses == 0);
  // Locked again, `driftwire serve passphrase reset` on the NAS clears it.
  for (int i = 0; i <= owner::kFreeMisses; ++i) (void)(*again)->unlock(wrong, nullptr, owner::kMinOps, owner::kMinMem);
  CHECK(owner::load_lockout(*n.store, n.fake_now).owner.locked(n.fake_now));
  REQUIRE(owner::reset(*n.store));
  init_passphrase(n);
  REQUIRE((*again)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
}

TEST_CASE("phone pairing: guesses at claims cannot lock the owner out", "[phone-pairing]") {
  nas n;
  init_passphrase(n);
  // Someone on the network who can write the share, before the owner claims.
  claimer guesser(n);
  const auto wrong = with_passphrase("not the passphrase at all");
  for (int i = 0; i <= owner::kFreeMisses; ++i) (void)guesser.claim(&wrong);
  std::string why;
  CHECK_FALSE(guesser.claim(&wrong, &why));
  CHECK(why == "locked-out");
  // The claim counter is locked: the owner's first claim waits for it, or for a reset on the NAS.
  claimer mac(n);
  const auto pass = with_passphrase(kPass);
  CHECK_FALSE(mac.claim(&pass, &why));
  CHECK(why == "locked-out");
  REQUIRE(owner::reset(*n.store));
  init_passphrase(n);
  REQUIRE(mac.claim(&pass));
  // Owned now: more guesses never reach the passphrase step, and the owner's re-claim and session go on.
  for (int i = 0; i <= owner::kFreeMisses + 1; ++i) (void)guesser.claim(&wrong);
  CHECK(owner::load_lockout(*n.store, std::time(nullptr)).owner.misses == 0);
  REQUIRE(mac.claim(&pass));
  auto s = mac.session();
  REQUIRE(s);
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
}

TEST_CASE("phone pairing: answers come at most one a second, and a cheap challenge is never answered", "[phone-pairing]") {
  nas n;
  n.answer_gap_ms = 60000;  // far more than a loaded machine takes between two answers
  n.srv->stop();
  n.srv.reset();
  n.start();
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  auto s = m.session();
  REQUIRE(s);
  const auto wrong = [](const owner::salt_t& salt, std::uint64_t ops, std::uint64_t mem) {
    return owner::derive("the wrong passphrase", salt, ops, mem);
  };
  std::string refusal;
  CHECK_FALSE((*s)->unlock(wrong, &refusal, owner::kMinOps, owner::kMinMem));
  CHECK(why_in(refusal) == "passphrase");
  CHECK_FALSE((*s)->unlock(wrong, &refusal, owner::kMinOps, owner::kMinMem));
  CHECK(why_in(refusal) == "slow-down");
  // Not counted: one miss so far.
  CHECK(owner::load_lockout(*n.store, std::time(nullptr)).owner.misses == 1);
  // A client that expects the real cost refuses one far below it, and sends nothing a fake could attack cheaply.
  auto cheap = (*s)->unlock(pass.sign, &refusal, owner::kOps, owner::kMem);
  REQUIRE_FALSE(cheap);
  CHECK(cheap.error() == mv::status::corrupt);
  // A claim pinned to another identity says nothing to this one.
  auto pinned = with_passphrase(kPass);
  pinned.service_key = random_key();
  std::string why;
  CHECK_FALSE(m.claim(&pinned, &why));
  CHECK(why == "wrong-service");
  // (The pinned claim's own answer would wait out the gap: its passing is the claim tests'.)
}

// ---- timed and scoped phones (docs/plans/nas-owner-and-guests.md §5) ------------------------

namespace grants = mv::driftwire::serve::grants;

std::string guest_code_request(const std::string& code, std::int64_t for_s) {
  return "{\"do\":\"guest_code\",\"code\":\"" + code + "\",\"ttl_ms\":60000,\"for_s\":" + std::to_string(for_s) + "}";
}

bool on_grants(nas& n, const key32& device) {
  std::vector<grants::grant> list;
  REQUIRE(grants::load(*n.store, list));
  const key32 pub = public_of(device);
  return std::any_of(list.begin(), list.end(), [&](const grants::grant& g) { return g.key == pub; });
}

TEST_CASE("phone pairing: set_addresses takes host:port or nothing, and leaves out what it is not given", "[phone-pairing]") {
  nas n;
  claimer m(n);
  REQUIRE(m.claim(nullptr));
  auto owner = m.session();
  REQUIRE(owner);
  CHECK((*owner)->caps().local.empty());  // none set yet: none sent
  CHECK(std::find((*owner)->caps().features.begin(), (*owner)->caps().features.end(), serve::kFeatureAddresses) !=
        (*owner)->caps().features.end());
  for (const char* bad : {R"({"do":"set_addresses","public":"no-port"})", R"({"do":"set_addresses","local":"a b:1"})",
                          R"({"do":"set_addresses","public":"x:0"})", R"({"do":"set_addresses","local":5})"}) {
    CHECK_FALSE((*owner)->admin(bad));
  }
  REQUIRE((*owner)->admin(R"({"do":"set_addresses","local":"192.168.1.20:7878","public":"home.duckdns.org:7878"})"));
  REQUIRE((*owner)->admin(R"({"do":"set_addresses","local":"192.168.1.31:7878"})"));
  {
    std::lock_guard lock(n.saved_m);
    REQUIRE_FALSE(n.saved.empty());
    CHECK(n.saved.back().local == "192.168.1.31:7878");
    CHECK(n.saved.back().public_name == "home.duckdns.org:7878");  // left out: kept
  }
  // Cleared by an empty one.
  REQUIRE((*owner)->admin(R"({"do":"set_addresses","public":""})"));
  std::lock_guard lock(n.saved_m);
  CHECK(n.saved.back().public_name.empty());
  CHECK(n.saved.back().local == "192.168.1.31:7878");
}

TEST_CASE("phone pairing: the owner can require phones to lock the app; taking it off needs the unlock", "[phone-pairing]") {
  // docs/plans/mobile.md §12: every paired phone hears it in its caps, and locks with Face ID or its passcode.
  nas n;
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  const key32 phone = random_key();
  REQUIRE(known::save(*n.store, {known::device{"iPhone", public_of(phone), {}, false}}));
  auto s = m.session();
  REQUIRE(s);
  const auto& features = (*s)->caps().features;
  CHECK(std::find(features.begin(), features.end(), serve::kFeaturePhoneLock) != features.end());
  {
    auto before = n.phone(phone);
    REQUIRE(before);
    CHECK_FALSE((*before)->caps().lock);  // not asked for yet
  }
  CHECK_FALSE((*s)->admin(R"({"do":"set_phone_lock"})"));
  CHECK_FALSE((*s)->admin(R"({"do":"set_phone_lock","on":"yes"})"));
  // On asks more of phones and adds no access: the device key is enough.
  auto status = (*s)->admin(R"({"do":"set_phone_lock","on":true})");
  REQUIRE(status);
  {
    std::lock_guard lock(n.saved_m);
    REQUIRE_FALSE(n.saved.empty());
    CHECK(n.saved.back().phone_lock);
  }
  {
    auto after = n.phone(phone);
    REQUIRE(after);
    CHECK((*after)->caps().lock);
  }
  auto o = (*s)->admin(R"({"do":"owner_status"})");
  REQUIRE(o);
  CHECK(o->find("\"phone_lock\":true") != std::string::npos);
  // Off takes a protection away: not without the unlock.
  std::string refusal;
  CHECK_FALSE((*s)->admin(R"({"do":"set_phone_lock","on":false})", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  {
    auto still = n.phone(phone);
    REQUIRE(still);
    CHECK((*still)->caps().lock);
  }
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  REQUIRE((*s)->admin(R"({"do":"set_phone_lock","on":false})"));
  auto off = n.phone(phone);
  REQUIRE(off);
  CHECK_FALSE((*off)->caps().lock);
}

TEST_CASE("phone pairing: the lock's PIN reaches phones as a verifier; a new one on a lock already on needs the unlock", "[phone-pairing]") {
  namespace pin = mv::driftwire::lock_pin;
  nas n;
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  const key32 phone = random_key();
  REQUIRE(known::save(*n.store, {known::device{"Apple TV", public_of(phone), {}, false}}));
  auto s = m.session();
  REQUIRE(s);
  const auto first = pin::make("246810", pin::kMinOps, pin::kMinMem);
  const auto second = pin::make("135790", pin::kMinOps, pin::kMinMem);
  REQUIRE(first);
  REQUIRE(second);
  const auto ask = [](bool on, const std::optional<pin::verifier>& v) {
    std::string r = std::string(R"({"do":"set_phone_lock","on":)") + (on ? "true" : "false");
    if (v) r += R"(,"pin":)" + pin::to_json(*v);
    return r + "}";
  };
  // Not a verifier, or a PIN with the lock off: refused.
  CHECK_FALSE((*s)->admin(R"({"do":"set_phone_lock","on":true,"pin":"246810"})"));
  CHECK_FALSE((*s)->admin(ask(false, first)));
  // Off to on with a PIN asks more of every device: the device key is enough.
  REQUIRE((*s)->admin(ask(true, first)));
  {
    auto tv = n.phone(phone);
    REQUIRE(tv);
    CHECK((*tv)->caps().lock);
    REQUIRE((*tv)->caps().lock_pin);
    CHECK(pin::check(*(*tv)->caps().lock_pin, "246810"));
  }
  auto o = (*s)->admin(R"({"do":"owner_status"})");
  REQUIRE(o);
  CHECK(o->find("\"phone_lock_pin\":true") != std::string::npos);
  // On again with no PIN (a desktop older than PINs) keeps it; the same PIN again needs nothing.
  REQUIRE((*s)->admin(ask(true, std::nullopt)));
  REQUIRE((*s)->admin(ask(true, first)));
  // Another PIN on a lock already on opens it to whoever knows that one: not without the unlock.
  std::string refusal;
  CHECK_FALSE((*s)->admin(ask(true, second), nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  REQUIRE((*s)->admin(ask(true, second)));
  {
    auto tv = n.phone(phone);
    REQUIRE(tv);
    REQUIRE((*tv)->caps().lock_pin);
    CHECK(pin::check(*(*tv)->caps().lock_pin, "135790"));
    CHECK_FALSE(pin::check(*(*tv)->caps().lock_pin, "246810"));
  }
  // Off takes the PIN with it.
  REQUIRE((*s)->admin(ask(false, std::nullopt)));
  {
    std::lock_guard lock(n.saved_m);
    REQUIRE_FALSE(n.saved.empty());
    CHECK_FALSE(n.saved.back().phone_lock_pin);
  }
  auto tv = n.phone(phone);
  REQUIRE(tv);
  CHECK_FALSE((*tv)->caps().lock);
  CHECK_FALSE((*tv)->caps().lock_pin);
}

TEST_CASE("phone pairing: a guest code pairs a phone for a time, then it is cut and refused as expired", "[phone-pairing]") {
  nas n;
  claimer m(n);
  REQUIRE(m.claim(nullptr));
  auto owner_session = m.session();
  REQUIRE(owner_session);
  const std::int64_t t0 = std::time(nullptr);
  n.fake_now = t0;
  const std::string code(32, 'c');
  REQUIRE((*owner_session)->admin(guest_code_request(code, 3600)));
  const key32 guest = random_key();
  auto phone = n.phone(guest, code, nullptr, "Guest phone");
  REQUIRE(phone);
  // Told its limit, so it can say so.
  CHECK((*phone)->caps().has_grant);
  CHECK((*phone)->caps().grant_expires == t0 + 3600);
  CHECK_FALSE((*phone)->caps().grant_scoped);
  // On the grants, never on the paired list (an older NAS, or an older Mac, would let it in for ever).
  CHECK(on_grants(n, guest));
  CHECK_FALSE(n.has_device(guest));
  auto devices = (*owner_session)->admin("{\"do\":\"devices\"}");
  REQUIRE(devices);
  CHECK(devices->find("Guest phone") == std::string::npos);
  auto listed = (*owner_session)->admin("{\"do\":\"grants\"}");
  REQUIRE(listed);
  CHECK(listed->find("Guest phone") != std::string::npos);
  CHECK(listed->find("\"guest\":true") != std::string::npos);
  // It reads like any phone meanwhile.
  CHECK((*phone)->roots());
  // The hour runs out: the running session is cut within the watch's 2 s, as a revoke is.
  n.fake_now = t0 + 3600;
  CHECK(eventually([&] { return (*phone)->closed(); }, 6));
  CHECK((*phone)->ended_why() == "expired");
  // And refused, saying why, distinct from a revoke.
  serve::refusal why = serve::refusal::none;
  CHECK_FALSE(n.phone(guest, {}, &why));
  CHECK(why == serve::refusal::expired);
  CHECK(n.srv->stats().expired >= 2);
  // Listed as expired for a week, for Extend; then dropped.
  listed = (*owner_session)->admin("{\"do\":\"grants\"}");
  REQUIRE(listed);
  CHECK(listed->find("\"expired\":true") != std::string::npos);
  n.fake_now = t0 + 3600 + grants::kExpiredKeptSeconds + 1;
  listed = (*owner_session)->admin("{\"do\":\"grants\"}");
  REQUIRE(listed);
  CHECK(listed->find("Guest phone") == std::string::npos);
}

TEST_CASE("phone pairing: an expired guest is let back in by a new code, or by an extension", "[phone-pairing]") {
  nas n;
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  auto s = m.session();
  REQUIRE(s);
  // A guest code adds access: it needs the passphrase.
  std::string refusal;
  CHECK_FALSE((*s)->admin(guest_code_request(std::string(32, 'd'), 60), nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  REQUIRE((*s)->admin(guest_code_request(std::string(32, 'd'), 60)));
  const key32 guest = random_key();
  const std::int64_t t0 = std::time(nullptr);
  n.fake_now = t0;
  REQUIRE(n.phone(guest, std::string(32, 'd')));
  n.fake_now = t0 + 61;
  serve::refusal why = serve::refusal::none;
  CHECK_FALSE(n.phone(guest, {}, &why));
  CHECK(why == serve::refusal::expired);
  // Re-invited: a new code redeemed by the same phone replaces its grant.
  REQUIRE((*s)->admin(guest_code_request(std::string(32, 'e'), 3600)));
  auto back = n.phone(guest, std::string(32, 'e'));
  REQUIRE(back);
  CHECK((*back)->caps().grant_expires == t0 + 61 + 3600);
  (*back)->close();
  const std::string key = mv::driftwire::key_hex(public_of(guest));
  // Shortening takes no passphrase and takes effect now; extending needs it.
  REQUIRE((*s)->admin("{\"do\":\"lock\"}"));
  REQUIRE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + key + "\",\"for_s\":10}"));
  n.fake_now = t0 + 61 + 11;
  CHECK_FALSE(n.phone(guest, {}, &why));
  CHECK(why == serve::refusal::expired);
  CHECK_FALSE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + key + "\",\"for_s\":86400}", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  CHECK_FALSE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + key + "\",\"forever\":true}", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  REQUIRE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + key + "\",\"for_s\":86400}"));
  REQUIRE(n.phone(guest));
  // Made unlimited: it moves to the paired list, and off the grants.
  REQUIRE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + key + "\",\"forever\":true}"));
  CHECK(n.has_device(guest));
  CHECK_FALSE(on_grants(n, guest));
  auto unlimited = n.phone(guest);
  REQUIRE(unlimited);
  CHECK_FALSE((*unlimited)->caps().has_grant);
  // Revoke takes it off whichever list it is on.
  REQUIRE((*s)->admin("{\"do\":\"revoke\",\"key\":\"" + key + "\"}"));
  CHECK_FALSE(n.has_device(guest));
  CHECK_FALSE(on_grants(n, guest));
}

TEST_CASE("phone pairing: an extension reaches a live session, and a stale code does not shut a live guest out", "[phone-pairing]") {
  nas n;
  claimer m(n);
  REQUIRE(m.claim(nullptr));
  auto s = m.session();
  REQUIRE(s);
  const std::int64_t t0 = std::time(nullptr);
  n.fake_now = t0;
  REQUIRE((*s)->admin(guest_code_request(std::string(32, 'a'), 3600)));
  const key32 guest = random_key();
  auto phone = n.phone(guest, std::string(32, 'a'));
  REQUIRE(phone);
  CHECK((*phone)->caps().grant_expires == t0 + 3600);
  // Extended while it reads: the session is refreshed so the phone learns the new end.
  const std::string key = mv::driftwire::key_hex(public_of(guest));
  REQUIRE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + key + "\",\"for_s\":86400}"));
  CHECK(eventually([&] { return (*phone)->closed(); }, 6));
  CHECK((*phone)->ended_why() == "folders-changed");
  auto again = n.phone(guest);
  REQUIRE(again);
  CHECK((*again)->caps().grant_expires == t0 + 86400);
  // A guest that scans an old, spent code is still let in on the grant it has.
  auto rescanned = n.phone(guest, std::string(32, 'a'));
  REQUIRE(rescanned);
  CHECK((*rescanned)->caps().grant_expires == t0 + 86400);
  // Made unlimited while connected: refreshed, and it comes back with no limit.
  REQUIRE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + key + "\",\"forever\":true}"));
  CHECK(eventually([&] { return (*rescanned)->closed(); }, 6));
  auto unlimited = n.phone(guest);
  REQUIRE(unlimited);
  CHECK_FALSE((*unlimited)->caps().has_grant);
  // Nothing in this was a revoke.
  CHECK((*again)->ended_why() != "revoked");
}

TEST_CASE("phone pairing: an unlimited phone that scans a guest code stays unlimited", "[phone-pairing]") {
  nas n;
  claimer m(n);
  REQUIRE(m.claim(nullptr));
  auto s = m.session();
  REQUIRE(s);
  const key32 phone = random_key();
  REQUIRE(known::save(*n.store, {known::device{"iPhone", public_of(phone), {}, false}}));
  REQUIRE((*s)->admin(guest_code_request(std::string(32, 'f'), 60)));
  auto c = n.phone(phone, std::string(32, 'f'));
  REQUIRE(c);
  CHECK_FALSE((*c)->caps().has_grant);
  CHECK(n.has_device(phone));
  CHECK_FALSE(on_grants(n, phone));
  // The code is spent: it pairs nothing else.
  serve::refusal why = serve::refusal::none;
  CHECK_FALSE(n.phone(random_key(), std::string(32, 'f'), &why));
  CHECK(why == serve::refusal::bad_code);
}

TEST_CASE("phone pairing: a scoped phone sees only its folders and the Catalogue; an emptied list is none", "[phone-pairing]") {
  nas n;
  claimer m(n);
  REQUIRE(m.claim(nullptr));
  put_file(n.share / "a.txt", "photo");
  put_file(n.share / ".mediaviewer" / "library.json", "{}");
  auto s = m.session();
  REQUIRE(s);
  const key32 phone = random_key();
  REQUIRE(known::save(*n.store, {known::device{"iPhone", public_of(phone), {}, false}}));
  const std::string key = mv::driftwire::key_hex(public_of(phone));
  auto c = n.phone(phone);
  REQUIRE(c);
  // Narrowed to no folders: cut at once with folders-changed, and back with the Catalogue alone.
  REQUIRE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + key + "\",\"forever\":true,\"roots\":[]}"));
  CHECK(eventually([&] { return (*c)->closed(); }, 6));
  CHECK((*c)->ended_why() == "folders-changed");
  CHECK(on_grants(n, phone));
  auto back = n.phone(phone);
  REQUIRE(back);
  CHECK((*back)->caps().grant_scoped);
  CHECK((*back)->caps().grant_expires == 0);
  auto roots = (*back)->roots();
  REQUIRE(roots);
  REQUIRE(roots->size() == 1);
  CHECK(roots->front().label == serve::kCatalogueLabel);
  mv::driftwire::serve::end_code code{};
  CHECK_FALSE((*back)->stat("a1a1a1a1a1a1a1a1", "a.txt", &code));
  CHECK(code == mv::driftwire::serve::end_code::refused);
  CHECK((*back)->stat(roots->front().id, "library.json"));
  (*back)->close();
  // Given Photos back (wider: with no passphrase set, the owner key is enough).
  REQUIRE((*s)->admin("{\"do\":\"grant\",\"key\":\"" + key + "\",\"forever\":true,\"roots\":[\"a1a1a1a1a1a1a1a1\"]}"));
  auto photos = n.phone(phone);
  REQUIRE(photos);
  CHECK((*photos)->stat("a1a1a1a1a1a1a1a1", "a.txt"));
}

TEST_CASE("phone pairing: a guest code from the NAS's command line is kept apart and pairs a timed phone", "[phone-pairing]") {
  nas n;
  const std::int64_t t0 = std::time(nullptr);
  n.fake_now = t0;
  grants::limit gives;
  gives.for_s = 7 * 24 * 3600;
  const std::string code = grants::issue_guest_code(*n.store, 600, gives, t0);
  REQUIRE(code.size() == 32);
  // Not in the old value: a NAS rolled back to before this would pair it unlimited.
  CHECK_FALSE(n.store->exists(serve::kPairCodesName));
  const key32 guest = random_key();
  auto c = n.phone(guest, code);
  REQUIRE(c);
  CHECK((*c)->caps().grant_expires == t0 + gives.for_s);
  CHECK(on_grants(n, guest));
  serve::refusal why = serve::refusal::none;
  CHECK_FALSE(n.phone(random_key(), code, &why));
  CHECK(why == serve::refusal::bad_code);
  // An older binary reads only the paired list: this phone is not on it, so it would be refused, not let in.
  CHECK_FALSE(n.has_device(guest));
}

TEST_CASE("phone pairing: grants and durations parse strictly", "[phone-pairing]") {
  CHECK(grants::parse_duration("24h") == 86400);
  CHECK(grants::parse_duration("7d") == 7 * 86400);
  CHECK(grants::parse_duration("90m") == 5400);
  CHECK(grants::parse_duration("3600") == 3600);
  CHECK_FALSE(grants::parse_duration("0"));
  CHECK_FALSE(grants::parse_duration("-1h"));
  CHECK_FALSE(grants::parse_duration("366d"));
  CHECK_FALSE(grants::parse_duration("1w"));
  CHECK_FALSE(grants::parse_duration("h"));
  grants::grant g;
  g.name = "x";
  g.expires = 0;
  CHECK_FALSE(grants::decode(grants::encode({g})));  // no limit at all belongs in the paired list
  g.roots = std::vector<std::string>{};
  const auto back = grants::decode(grants::encode({g}));
  REQUIRE(back);
  REQUIRE(back->front().roots);
  CHECK(back->front().roots->empty());  // empty stays empty: none, never all
  CHECK_FALSE(back->front().allows("a1a1a1a1a1a1a1a1", false));
  CHECK(back->front().allows("a1a1a1a1a1a1a1a1", true));
}

// ---- the Mac's side of the passphrase and timed phones (desk) ---------------------------------

std::string why_desk(desk::desk& d) { return why_in(d.last_refusal()); }

TEST_CASE("phone pairing: the Mac chooses the passphrase at its claim, then unlocks, locks and adds a guest", "[phone-pairing]") {
  nas n;
  desktop mac;
  // A NAS with none: the claim chooses one, and the Mac keeps the key it made for ten minutes.
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), "", kPass, true));
  owner::verifier v;
  REQUIRE(owner::load(*n.store, v) == owner::stored::set);
  auto status = mac.d->owner_status();
  REQUIRE(status);
  CHECK(status->passphrase == "set");
  CHECK(std::find(status->features.begin(), status->features.end(), "passphrase") != status->features.end());
  CHECK(status->unlocked_s > 0);
  // Adding needs an unlock: the kept key does it, with nobody asked.
  REQUIRE(mac.d->start_pairing());
  CHECK(mac.d->last_refusal() == "{}");
  // Locked: the next addition is refused, and says why, until the person unlocks again.
  REQUIRE(mac.d->lock());
  CHECK_FALSE(mac.d->start_pairing());
  CHECK(why_desk(*mac.d) == "needs-unlock");
  CHECK_FALSE(mac.d->unlock("not the passphrase at all"));
  CHECK(why_desk(*mac.d) == "passphrase");
  REQUIRE(mac.d->unlock(kPass));
  // A guest code: its phone is on the NAS's grants and the Mac's own, never on either paired list.
  auto guest_code = mac.d->start_pairing(desk::kDefaultPairTtlMs, 24 * 3600);
  REQUIRE(guest_code);
  const key32 guest = random_key();
  auto phone = n.phone(guest, guest_code->code, nullptr, "Visitor");
  REQUIRE(phone);
  CHECK((*phone)->caps().has_grant);
  auto rows = mac.d->refresh_devices();
  REQUIRE(rows);
  const key32 pub = public_of(guest);
  const auto it = std::find_if(rows->begin(), rows->end(), [&](const desk::device_row& r) { return r.key == pub; });
  REQUIRE(it != rows->end());
  CHECK(it->limited);
  CHECK(it->guest);
  CHECK(it->expires > 0);
  CHECK(known::load_named(*mac.store, desk::kDevicesName).empty());  // the Mac's paired list: unlimited only
  {
    // The timed list the nearby service is given: the guest, with its end.
    auto bytes = mac.store->get(desk::kGrantsName);
    REQUIRE(bytes);
    auto kept = mv::driftwire::serve::grants::decode(std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
    REQUIRE(kept);
    REQUIRE(kept->size() == 1);
    CHECK(kept->front().key == pub);
    CHECK(kept->front().guest);
    CHECK(kept->front().expires == it->expires);
  }
  // Removing is the device key's alone, even locked.
  REQUIRE(mac.d->lock());
  REQUIRE(mac.d->revoke(pub));
  rows = mac.d->refresh_devices();
  REQUIRE(rows);
  CHECK(std::none_of(rows->begin(), rows->end(), [&](const desk::device_row& r) { return r.key == pub; }));
}

TEST_CASE("phone pairing: the Mac proves a passphrase set at init, extends a guest, and changes it", "[phone-pairing]") {
  nas n;
  init_passphrase(n);
  desktop mac;
  // No passphrase: refused, and it says so.
  CHECK_FALSE(mac.d->claim(utf8(n.share), n.local(), ""));
  CHECK(why_desk(*mac.d) == "passphrase");
  // Choosing a new one on a NAS that has one never replaces it: it is checked, and wrong.
  CHECK_FALSE(mac.d->claim(utf8(n.share), n.local(), "", "a different long passphrase", true));
  CHECK(why_desk(*mac.d) == "passphrase");
  // Too short is said as such, before anything is written to the share.
  CHECK_FALSE(mac.d->claim(utf8(n.share), n.local(), "", "short", true));
  CHECK(why_desk(*mac.d) == "passphrase-short");
  CHECK_FALSE(fs::exists(n.share / serve::kClaimTokenFile));
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), "", kPass, false));
  auto code = mac.d->start_pairing(desk::kDefaultPairTtlMs, 3600);
  REQUIRE(code);
  const key32 guest = random_key();
  const std::int64_t t0 = std::time(nullptr);
  n.fake_now = t0;
  REQUIRE(n.phone(guest, code->code));
  const key32 pub = public_of(guest);
  // Extended from the card: a longer end.
  REQUIRE(mac.d->grant(pub, 7 * 24 * 3600));
  auto rows = mac.d->refresh_devices();
  REQUIRE(rows);
  const auto row = std::find_if(rows->begin(), rows->end(), [&](const desk::device_row& r) { return r.key == pub; });
  REQUIRE(row != rows->end());
  CHECK(row->expires == t0 + 7 * 24 * 3600);
  // Made unlimited: it moves to the paired lists.
  REQUIRE(mac.d->grant(pub, 0));
  rows = mac.d->refresh_devices();
  REQUIRE(rows);
  CHECK(std::any_of(rows->begin(), rows->end(), [&](const desk::device_row& r) { return r.key == pub && !r.limited; }));
  CHECK(known::load_named(*mac.store, desk::kDevicesName).size() == 1);
  // A new passphrase, and the old one no longer unlocks.
  REQUIRE(mac.d->set_passphrase("the replacement passphrase"));
  REQUIRE(mac.d->lock());
  CHECK_FALSE(mac.d->unlock(kPass));
  REQUIRE(mac.d->unlock("the replacement passphrase"));
  REQUIRE(mac.d->start_pairing());
}

TEST_CASE("phone pairing: right after an unlock the next action goes through, and a changed passphrase drops the key", "[phone-pairing]") {
  nas n;
  n.answer_gap_ms = 60000;  // wrong answers a minute apart: a right one never waits
  n.srv->stop();
  n.srv.reset();
  n.start();
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), "", kPass, true));
  REQUIRE(mac.d->unlock(kPass));
  mac.d->release();  // the card lets the session go between requests
  // A new session needs an unlock: the kept key answers at once, and is not turned away as too soon.
  REQUIRE(mac.d->start_pairing());
  auto status = mac.d->owner_status();
  REQUIRE(status);
  CHECK(status->unlocked_s > 0);
  // A wrong key is forgotten: the passphrase changed on the NAS meanwhile.
  init_passphrase(n, "the replacement passphrase");
  n.srv->stop();
  n.srv.reset();
  n.answer_gap_ms = 0;
  n.start();
  REQUIRE(mac.d->set_local(n.local()));  // the restarted service listens on a new port
  CHECK_FALSE(mac.d->start_pairing());
  status = mac.d->owner_status();
  REQUIRE(status);
  CHECK(status->unlocked_s == 0);
}

TEST_CASE("phone pairing: the route carries the passphrase and the limits to the card", "[phone-pairing]") {
  nas n;
  desktop mac;
  // Written, not pasted: a Windows path's backslashes are escapes in JSON.
  mv::json::writer req;
  req.begin_object().key("share").string(utf8(n.share)).key("local").string(n.local());
  req.key("passphrase").string(kPass).key("new_passphrase").boolean(true).end_object();
  auto claimed = desk::route_request(*mac.d, "phone", "claim", req.str());
  INFO("claim: " << (claimed ? std::string("ok") : std::string(mv::status_name(claimed.error()))));
  REQUIRE(claimed);
  auto status = desk::route_request(*mac.d, "phone", "owner_status", "{}");
  REQUIRE(status);
  CHECK(status->find("\"passphrase\":\"set\"") != std::string::npos);
  auto pair = desk::route_request(*mac.d, "phone", "pair", "{\"for_s\":3600}");
  REQUIRE(pair);
  const auto doc = mv::json::parse(*pair, 2);
  REQUIRE(doc);
  REQUIRE(n.phone(random_key(), *doc->str("code")));
  auto devices = desk::route_request(*mac.d, "phone", "devices", "{}");
  REQUIRE(devices);
  CHECK(devices->find("\"limited\":true") != std::string::npos);
  CHECK(devices->find("\"guest\":true") != std::string::npos);
  REQUIRE(desk::route_request(*mac.d, "phone", "lock", "{}"));
  CHECK_FALSE(desk::route_request(*mac.d, "phone", "pair", "{}"));
  auto why = desk::route_request(*mac.d, "phone", "last_refusal", "{}");
  REQUIRE(why);
  CHECK(why_in(*why) == "needs-unlock");
  REQUIRE(desk::route_request(*mac.d, "phone", "unlock", std::string("{\"passphrase\":\"") + kPass + "\"}"));
  CHECK(desk::route_request(*mac.d, "phone", "pair", "{}"));
}

TEST_CASE("phone pairing: a phone is never told the salt", "[phone-pairing]") {
  nas n;
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  const key32 phone = random_key();
  REQUIRE(known::save(*n.store, {known::device{"iPhone", public_of(phone), {}, false}}));
  serve::client::options o;
  o.access_key = n.access;
  o.device_key = phone;
  o.service_key = n.identity;
  o.ops = serve::kAllOps | serve::kAdminOp;
  auto c = serve::client::open(n.connect(), o);
  REQUIRE(c);
  CHECK((*c)->caps().passphrase.empty());
  CHECK((*c)->caps().features.empty());
  std::string refusal;
  auto challenge = (*c)->admin("{\"do\":\"challenge\"}", nullptr, &refusal);
  CHECK_FALSE(challenge);
  CHECK(refusal.find("salt") == std::string::npos);
}

TEST_CASE("phone pairing: a claim whose answer was lost is answered again for its owner", "[phone-pairing]") {
  nas n;
  const key32 device = random_key();
  const auto write_proof = [&](std::string_view nonce) {
    put_file(n.share / serve::kClaimProofFile, nonce);
    return true;
  };
  const auto with_token = [&](const std::string& token) {
    put_file(n.share / serve::kClaimTokenFile, token);
    return serve::claim_key(token);
  };
  // A link that goes deaf once the proof is written: the service's answer never arrives here.
  class deafening final : public sp::link {
   public:
    explicit deafening(std::shared_ptr<sp::link> in) : in_(std::move(in)) {}
    mv::expected write_all(std::span<const std::uint8_t> b) override { return in_->write_all(b); }
    mv::result<std::size_t> read_some(std::span<std::uint8_t> into, int ms) override {
      auto n = in_->read_some(into, ms);
      if (deaf.load()) return mv::err(mv::status::io);
      return n;
    }
    void shutdown() noexcept override { in_->shutdown(); }
    sp::transport via() const noexcept override { return in_->via(); }
    std::atomic<bool> deaf{false};

   private:
    std::shared_ptr<sp::link> in_;
  };
  auto drop = std::make_shared<deafening>(n.connect());
  auto lost = serve::claim(drop, with_token(std::string(64, 'a')), device, "Mac", [&](std::string_view nonce) {
    write_proof(nonce);
    drop->deaf = true;
    return true;
  }, soon());
  REQUIRE_FALSE(lost);
  CHECK(lost.error() == mv::status::timeout);  // "it may have gone through": not a refusal
  for (int i = 0; i < 250 && !n.store->exists(serve::kOwnerName); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  REQUIRE(n.store->exists(serve::kOwnerName));  // the service took it
  // The same Mac claims again: same keys back, nothing changed on the service.
  const auto roots_before = n.srv->roots().size();
  auto again = serve::claim(n.connect(), with_token(std::string(64, 'b')), device, "Mac", write_proof, soon());
  REQUIRE(again);
  CHECK(again->access_key == n.access);
  CHECK(again->identity == n.identity);
  CHECK(n.srv->roots().size() == roots_before);
  // Anyone else with a token and a proof is still refused.
  auto other = serve::claim(n.connect(), with_token(std::string(64, 'c')), random_key(), "Other", write_proof, soon());
  REQUIRE_FALSE(other);
  CHECK(other.error() == mv::status::permission_denied);
}

// ---- pairing codes --------------------------------------------------------------------------

TEST_CASE("phone pairing: a code pairs a phone once", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  auto p = mac.d->start_pairing();
  REQUIRE(p);
  CHECK(p->code.size() == serve::kPairCodeChars);
  CHECK(p->expires_unix > std::time(nullptr));
  CHECK(p->service.access_key == n.access);

  const key32 phone = random_key();
  auto c = n.phone(phone, p->code);
  REQUIRE(c);
  CHECK((*c)->roots());  // a session like any paired device's
  (*c).reset();
  REQUIRE(n.has_device(phone));

  // No code needed any more.
  CHECK(n.phone(phone));

  // The Mac shows the phone it added, by the name the phone gave.
  auto list = mac.d->refresh_devices();
  REQUIRE(list);
  REQUIRE(list->size() == 1);
  CHECK((*list)[0].name == "iPhone");
  CHECK((*list)[0].key == public_of(phone));
  CHECK(mac.d->devices().size() == 1);

  // A second phone cannot use it.
  serve::refusal why = serve::refusal::none;
  const key32 other = random_key();
  auto used = n.phone(other, p->code, &why);
  REQUIRE_FALSE(used);
  CHECK(why == serve::refusal::bad_code);
  CHECK_FALSE(n.has_device(other));
}

TEST_CASE("phone pairing: an expired code pairs nothing", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  auto p = mac.d->start_pairing(40);
  REQUIRE(p);
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  serve::refusal why = serve::refusal::none;
  const key32 phone = random_key();
  auto late = n.phone(phone, p->code, &why);
  REQUIRE_FALSE(late);
  CHECK(why == serve::refusal::bad_code);
  CHECK_FALSE(n.has_device(phone));
}

TEST_CASE("phone pairing: a made-up code is refused and no code is not a pairing", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  auto p = mac.d->start_pairing();
  REQUIRE(p);
  serve::refusal why = serve::refusal::none;
  const key32 phone = random_key();
  auto wrong = n.phone(phone, std::string(32, 'f'), &why);
  REQUIRE_FALSE(wrong);
  CHECK(why == serve::refusal::bad_code);
  auto none = n.phone(phone, {}, &why);
  REQUIRE_FALSE(none);
  CHECK(why == serve::refusal::not_paired);
  CHECK_FALSE(n.has_device(phone));
  // The real one was not spent by either.
  CHECK(n.phone(phone, p->code));
}

TEST_CASE("phone pairing: a phone already paired that scans again goes on, and spends that code", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  auto first = mac.d->start_pairing();
  REQUIRE(first);
  const key32 phone = random_key();
  REQUIRE(n.phone(phone, first->code));
  // A second scan, from the same phone, with a new code.
  auto again = mac.d->start_pairing();
  REQUIRE(again);
  auto c = n.phone(phone, again->code);
  REQUIRE(c);
  CHECK((*c)->roots());
  // That code is gone: no other device can use it.
  serve::refusal why = serve::refusal::none;
  const key32 other = random_key();
  CHECK_FALSE(n.phone(other, again->code, &why));
  CHECK(why == serve::refusal::bad_code);
  CHECK_FALSE(n.has_device(other));
  // A paired phone holding a stale code is still a paired phone.
  CHECK(n.phone(phone, first->code));
}

TEST_CASE("phone pairing: a new code replaces the one waiting, and cancelling withdraws it", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  auto first = mac.d->start_pairing();
  REQUIRE(first);
  auto second = mac.d->start_pairing();
  REQUIRE(second);
  serve::refusal why = serve::refusal::none;
  const key32 a = random_key(), b = random_key();
  CHECK_FALSE(n.phone(a, first->code, &why));  // a photo of the first QR
  CHECK(why == serve::refusal::bad_code);
  // Cancel on the card: the one showing is withdrawn too.
  REQUIRE(mac.d->stop_pairing());
  why = serve::refusal::none;
  CHECK_FALSE(n.phone(b, second->code, &why));
  CHECK(why == serve::refusal::bad_code);
  CHECK_FALSE(n.has_device(a));
  CHECK_FALSE(n.has_device(b));
}

TEST_CASE("phone pairing: the Mac can tell when its code has been used", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  const key32 phone = random_key();
  auto first = mac.d->start_pairing();
  REQUIRE(first);
  REQUIRE(n.phone(phone, first->code));
  auto again = mac.d->start_pairing();
  REQUIRE(again);
  CHECK(mac.d->pairing_waiting() == true);
  REQUIRE(n.phone(phone, again->code));  // a re-scan by a phone already paired: nothing new in the list
  auto list = mac.d->refresh_devices();  // what the card's poll reads
  REQUIRE(list);
  CHECK(list->size() == 1);
  CHECK(mac.d->pairing_waiting() == false);
}

// ---- who may administer ----------------------------------------------------------------------

TEST_CASE("phone pairing: a computer administers only behind the owner's passphrase; a phone never", "[phone-pairing][remote-admin]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  auto p = mac.d->start_pairing();
  REQUIRE(p);
  // A phone paired for good is never offered it: it is never told the salt.
  const key32 phone = random_key();
  REQUIRE(n.phone(phone, p->code));
  serve::client::options po;
  po.access_key = n.access;
  po.device_key = phone;
  po.service_key = n.identity;
  po.id = "bbbbbbbbbbbbbbbb";
  po.ops = serve::kAllOps | serve::kAdminOp;
  {
    auto pc = serve::client::open(n.connect(), po);
    REQUIRE(pc);
    CHECK(((*pc)->caps().ops & serve::kAdminOp) == 0);
    auto refused = (*pc)->admin("{\"do\":\"challenge\"}");
    REQUIRE_FALSE(refused);
    CHECK(refused.error() == mv::status::permission_denied);
  }

  // A computer (the Mac administering the PC): paired as a desktop.
  p = mac.d->start_pairing();
  REQUIRE(p);
  const key32 laptop = random_key();
  serve::client::options o;
  o.access_key = n.access;
  o.device_key = laptop;
  o.service_key = n.identity;
  o.id = "cccccccccccccccc";
  o.device_name = "MacBook";
  o.device_kind = serve::kDeviceDesktop;
  o.pair_code = p->code;
  o.ops = serve::kAllOps | serve::kAdminOp;
  REQUIRE(serve::client::open(n.connect(), o));
  o.pair_code.clear();
  const auto open = [&] {
    auto c = serve::client::open(n.connect(), o);
    REQUIRE(c);
    return std::move(*c);
  };
  auto c = open();
  // Offered (remote-admin.md), but it is not the owner: no passphrase set, so nothing at all
  // (where the owner's own key would be enough).
  REQUIRE(((c)->caps().ops & serve::kAdminOp) != 0);
  CHECK(c->caps().role == "view");  // its own role, not "admin"
  std::string refusal;
  CHECK_FALSE(c->admin("{\"do\":\"devices\"}", nullptr, &refusal));
  CHECK(why_in(refusal) == "no-passphrase");
  CHECK_FALSE(c->admin("{\"do\":\"challenge\"}", nullptr, &refusal));
  CHECK(why_in(refusal) == "no-passphrase");

  // With one set: even reading needs the unlock.
  init_passphrase(n);
  CHECK_FALSE(c->admin("{\"do\":\"devices\"}", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  CHECK_FALSE(c->admin("{\"do\":\"people\"}", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  CHECK(c->admin("{\"do\":\"owner_status\"}"));  // only says whether it is unlocked

  // A wrong passphrase counts toward the owner's lock-out like any other.
  CHECK_FALSE(c->unlock([](const owner::salt_t& salt, std::uint64_t ops, std::uint64_t mem) {
    return owner::derive("not the passphrase at all", salt, ops, mem);
  }, &refusal, owner::kMinOps, owner::kMinMem));
  CHECK(why_in(refusal) == "passphrase");

  // The right one: the owner's verbs, for this session alone, and the host sees it.
  const auto pass = with_passphrase(kPass);
  REQUIRE(c->unlock(pass.sign, &refusal, owner::kMinOps, owner::kMinMem));
  CHECK(c->admin("{\"do\":\"devices\"}"));
  // The host's own card says so on the computer's row (a computer is on the grants list).
  auto owner_view = c->admin("{\"do\":\"grants\"}");
  REQUIRE(owner_view);
  CHECK(owner_view->find("\"admin_now\":true") != std::string::npos);
  CHECK(c->admin("{\"do\":\"person_set\",\"name\":\"Tristan\",\"role\":\"change\"}"));
  CHECK(n.srv->stats().remote_unlocks == 1);
  auto other = open();
  CHECK_FALSE(other->admin("{\"do\":\"devices\"}", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");

  // Locked again: back to nothing, and the host no longer lists it as signed in.
  REQUIRE(c->admin("{\"do\":\"lock\"}"));
  CHECK_FALSE(c->admin("{\"do\":\"devices\"}", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  REQUIRE(c->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  n.steady_skew_s = owner::kUnlockSeconds + 1;
  CHECK_FALSE(c->admin("{\"do\":\"devices\"}", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
}

TEST_CASE("phone pairing: a guest or a timed device is never offered admin", "[phone-pairing][remote-admin]") {
  nas n;
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  auto s = m.session();
  REQUIRE(s);
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  const std::string code(32, 'c');
  REQUIRE((*s)->admin("{\"do\":\"guest_code\",\"code\":\"" + code + "\",\"ttl_ms\":60000,\"for_s\":3600}"));
  // A computer that paired with a guest code: timed, so never.
  const key32 guest = random_key();
  serve::client::options o;
  o.access_key = n.access;
  o.device_key = guest;
  o.service_key = n.identity;
  o.id = "bbbbbbbbbbbbbbbb";
  o.device_name = "Visitor's laptop";
  o.device_kind = serve::kDeviceDesktop;
  o.pair_code = code;
  o.ops = serve::kAllOps | serve::kAdminOp;
  auto c = serve::client::open(n.connect(), o);
  REQUIRE(c);
  CHECK(((*c)->caps().ops & serve::kAdminOp) == 0);
  auto refused = (*c)->admin("{\"do\":\"challenge\"}");
  REQUIRE_FALSE(refused);
  CHECK(refused.error() == mv::status::permission_denied);
}

// ---- a named folder's trash (#834, wire/serve_trash.h) -----------------------------------

namespace {

constexpr const char* kShareId = "a1a1a1a1a1a1a1a1";

std::string trash_verb(std::string_view verb, std::string_view more = {}) {
  return "{\"do\":\"" + std::string(verb) + "\",\"root\":\"" + kShareId + "\"" + std::string(more) + "}";
}

std::string restore_verb(std::string_view day, std::string_view rel) {
  mv::json::writer w;
  w.begin_object().key("do").string("trash_restore").key("root").string(kShareId);
  w.key("day").string(day).key("rel").string(rel).end_object();
  return w.take();
}

std::string file_text(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// The day a delete files under now (UTC), as the service names it.
std::string today_utc() {
  using namespace std::chrono;
  const year_month_day d{floor<days>(system_clock::now())};
  char buf[16];
  std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", static_cast<int>(d.year()), static_cast<unsigned>(d.month()),
                static_cast<unsigned>(d.day()));
  return buf;
}

// A phone paired for good with `code`, asking to change files (it deletes as the viewer does).
std::unique_ptr<serve::client> change_phone(nas& n, const std::string& code) {
  serve::client::options o;
  o.access_key = n.access;
  o.device_key = random_key();
  o.service_key = n.identity;
  o.id = "dddddddddddddddd";
  o.device_name = "iPhone";
  o.pair_code = code;
  o.ops = serve::kAllOps | serve::kWriteOp | serve::kChangeOps | serve::kAdminOp;
  auto c = serve::client::open(n.connect(), o);
  REQUIRE(c);
  return std::move(*c);
}

struct trash_owner {
  nas n;
  claimer m{n};
  serve::claim_passphrase pass = with_passphrase(kPass);
  std::unique_ptr<serve::client> s;
  trash_owner() {
    REQUIRE(m.claim(&pass));
    auto c = m.session();
    REQUIRE(c);
    s = std::move(*c);
  }
  void unlock() { REQUIRE(s->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem)); }
  std::optional<mv::json::value> ask(const std::string& request, std::string* refusal = nullptr,
                                     serve::end_code* code = nullptr) {
    auto a = s->admin(request, code, refusal);
    if (!a) return std::nullopt;
    auto doc = mv::json::parse(*a, 6);
    REQUIRE(doc);
    return doc;
  }
  fs::path trash() const { return n.share / serve::kTrashFolder; }
};

}  // namespace

TEST_CASE("serve trash: the owner sees what was deleted by day, and puts it back where it was",
          "[phone-pairing][serve-trash]") {
  trash_owner o;
  put_file(o.n.share / "Trips" / "2026" / "beach.jpg", "beach");
  put_file(o.n.share / "top.jpg", "top");
  o.unlock();
  REQUIRE(o.s->admin("{\"do\":\"pair_code\",\"code\":\"" + std::string(32, 'c') + "\",\"ttl_ms\":60000}"));
  {
    auto phone = change_phone(o.n, std::string(32, 'c'));
    serve::client::change_refused why;
    REQUIRE(phone->remove(kShareId, "Trips/2026/beach.jpg", &why));
    REQUIRE(phone->remove(kShareId, "top.jpg", &why));
    // The phone is never offered the owner's verbs, so it never sees the trash.
    CHECK((phone->caps().ops & serve::kAdminOp) == 0);
    CHECK_FALSE(phone->admin(trash_verb("trash_list")));
  }
  const std::string day = today_utc();
  REQUIRE_FALSE(fs::exists(o.n.share / "top.jpg"));

  // Listing: by day, with each file's sub-path where it was, its size and time.
  auto listed = o.ask(trash_verb("trash_list"));
  REQUIRE(listed);
  CHECK(listed->integer("count") == 2);
  CHECK(listed->integer("bytes") == 8);
  CHECK(listed->boolean("capped") == false);
  CHECK_FALSE(listed->find("next"));
  const auto* days = listed->find("days");
  REQUIRE(days);
  REQUIRE(days->a.size() == 1);
  CHECK(*days->a[0].str("day") == day);
  CHECK(days->a[0].integer("count") == 2);
  const auto* entries = listed->find("entries");
  REQUIRE(entries);
  REQUIRE(entries->a.size() == 2);
  CHECK(*entries->a[0].str("rel") == "Trips/2026/beach.jpg");
  CHECK(entries->a[0].integer("size") == 5);
  CHECK(entries->a[0].integer("mtime").value_or(0) > 0);
  CHECK(*entries->a[1].str("rel") == "top.jpg");
  CHECK(*entries->a[1].str("day") == day);
  // The server's folder report counts it.
  auto roots = o.ask("{\"do\":\"roots\"}");
  REQUIRE(roots);
  const auto* trash_size = roots->find("roots")->a[0].find("trash");
  REQUIRE(trash_size);
  CHECK(trash_size->integer("bytes") == 8);
  CHECK(trash_size->integer("files") == 2);
  // Pages: one entry at a time, "next" says where the next begins.
  auto first = o.ask(trash_verb("trash_list", ",\"limit\":1"));
  REQUIRE(first);
  CHECK(first->find("entries")->a.size() == 1);
  CHECK(first->integer("next") == 1);
  auto second = o.ask(trash_verb("trash_list", ",\"offset\":1,\"limit\":1"));
  REQUIRE(second);
  CHECK(*second->find("entries")->a[0].str("rel") == "top.jpg");
  CHECK_FALSE(second->find("next"));

  // Back to where it was, its folders made again.
  fs::remove_all(o.n.share / "Trips");
  auto back = o.ask(restore_verb(day, "Trips/2026/beach.jpg"));
  REQUIRE(back);
  CHECK(*back->str("rel") == "Trips/2026/beach.jpg");
  CHECK(file_text(o.n.share / "Trips" / "2026" / "beach.jpg") == "beach");
  CHECK_FALSE(fs::exists(o.trash() / day / "Trips"));  // its empty folders in the trash go
  // Not there any more: not found.
  serve::end_code code{};
  std::string refusal;
  CHECK_FALSE(o.ask(restore_verb(day, "Trips/2026/beach.jpg"), &refusal, &code));
  CHECK(code == serve::end_code::not_found);

  // A name taken since: " (2)", and the file there is never replaced.
  put_file(o.n.share / "top.jpg", "a new top");
  back = o.ask(restore_verb(day, "top.jpg"));
  REQUIRE(back);
  CHECK(*back->str("rel") == "top (2).jpg");
  CHECK(file_text(o.n.share / "top.jpg") == "a new top");
  CHECK(file_text(o.n.share / "top (2).jpg") == "top");
  // The day is empty now, so it goes; the list says nothing is there.
  CHECK_FALSE(fs::exists(o.trash() / day));
  listed = o.ask(trash_verb("trash_list"));
  REQUIRE(listed);
  CHECK(listed->integer("count") == 0);
  CHECK(listed->find("entries")->a.empty());
  roots = o.ask("{\"do\":\"roots\"}");
  REQUIRE(roots);
  CHECK_FALSE(roots->find("roots")->a[0].find("trash"));
}

TEST_CASE("serve trash: a restore never reaches outside the folder or its trash", "[phone-pairing][serve-trash]") {
  trash_owner o;
  o.unlock();
  const std::string day = "2026-12-01";
  put_file(o.trash() / day / "Album" / "a.jpg", "a");
  const fs::path outside = o.n.dir.root() / "outside";
  put_file(outside / "secret.txt", "secret");
  serve::end_code code{};
  std::string refusal;
  for (const auto& [d, rel] : std::vector<std::pair<std::string, std::string>>{
           {day, "../../outside/secret.txt"},
           {day, "/etc/hosts"},
           {day, "Album\\a.jpg"},
           {day, ".hidden/a.jpg"},
           {day, ""},
           {"../outside", "secret.txt"},
           {"2026-13-40", "Album/a.jpg"},
           {"2026-12-1", "Album/a.jpg"},
           {"", "Album/a.jpg"}}) {
    INFO(d << " " << rel);
    CHECK_FALSE(o.ask(restore_verb(d, rel), &refusal, &code));
    CHECK(code == serve::end_code::refused);
    CHECK(why_in(refusal) == serve::kWhyPath);
  }
  // A folder is not a file: only what the list offers comes back.
  CHECK_FALSE(o.ask(restore_verb(day, "Album"), &refusal, &code));
  CHECK(code == serve::end_code::refused);
  // Another folder's id, or none: not found.
  CHECK_FALSE(o.ask("{\"do\":\"trash_restore\",\"root\":\"ffffffffffffffff\",\"day\":\"2026-12-01\",\"rel\":\"Album/a.jpg\"}",
                    &refusal, &code));
  CHECK(code == serve::end_code::not_found);
#if !defined(_WIN32)
  // A link in the trash is never listed nor followed; nor is one in the folder on the way back.
  fs::create_symlink(outside / "secret.txt", o.trash() / day / "link.txt");
  auto listed = o.ask(trash_verb("trash_list"));
  REQUIRE(listed);
  REQUIRE(listed->find("entries")->a.size() == 1);
  CHECK(*listed->find("entries")->a[0].str("rel") == "Album/a.jpg");
  CHECK_FALSE(o.ask(restore_verb(day, "link.txt"), &refusal, &code));
  CHECK(code == serve::end_code::refused);
  CHECK(file_text(outside / "secret.txt") == "secret");
  fs::create_directory_symlink(outside, o.n.share / "Album");
  CHECK_FALSE(o.ask(restore_verb(day, "Album/a.jpg"), &refusal, &code));
  CHECK(code == serve::end_code::refused);
  CHECK(why_in(refusal) == serve::kWhyPath);
  CHECK_FALSE(fs::exists(outside / "a.jpg"));
  CHECK(file_text(o.trash() / day / "Album" / "a.jpg") == "a");  // still in the trash
  fs::remove(o.n.share / "Album");
#endif
  // And the plain case still works.
  auto back = o.ask(restore_verb(day, "Album/a.jpg"));
  REQUIRE(back);
  CHECK(file_text(o.n.share / "Album" / "a.jpg") == "a");
}

TEST_CASE("serve trash: emptying deletes whole days for good, all of them or only older ones",
          "[phone-pairing][serve-trash]") {
  trash_owner o;
  o.unlock();
  // 2026-12-14 12:00 UTC on the service's clock.
  o.n.fake_now = 1797249600;
  put_file(o.trash() / "2026-12-14" / "today.jpg", "1234");
  put_file(o.trash() / "2026-12-01" / "Trip" / "a.jpg", "12345");
  put_file(o.trash() / "2026-12-01" / "Trip" / "b.jpg", "123");
  put_file(o.trash() / "2026-11-01" / "old.jpg", "12");
  put_file(o.trash() / "notes" / "keep.txt", "not a day");  // not the trash's: left alone
  put_file(o.n.share / "kept.jpg", "kept");

  serve::end_code code{};
  std::string refusal;
  CHECK_FALSE(o.ask(trash_verb("trash_empty", ",\"older_than_days\":-1"), &refusal, &code));
  CHECK(code == serve::end_code::bad_request);
  CHECK_FALSE(o.ask(trash_verb("trash_empty", ",\"older_than_days\":\"ten\""), &refusal, &code));
  CHECK(code == serve::end_code::bad_request);

  // Ten days or older: the 1st of December (13 days) and November.
  auto gone = o.ask(trash_verb("trash_empty", ",\"older_than_days\":10"));
  REQUIRE(gone);
  CHECK(gone->integer("count") == 3);
  CHECK(gone->integer("bytes") == 10);
  CHECK(gone->integer("days") == 2);
  CHECK(gone->integer("left") == 0);
  CHECK_FALSE(fs::exists(o.trash() / "2026-12-01"));
  CHECK_FALSE(fs::exists(o.trash() / "2026-11-01"));
  CHECK(file_text(o.trash() / "2026-12-14" / "today.jpg") == "1234");
  auto listed = o.ask(trash_verb("trash_list"));
  REQUIRE(listed);
  CHECK(listed->integer("count") == 1);

  // Everything else.
  gone = o.ask(trash_verb("trash_empty"));
  REQUIRE(gone);
  CHECK(gone->integer("count") == 1);
  CHECK(gone->integer("bytes") == 4);
  CHECK_FALSE(fs::exists(o.trash() / "2026-12-14"));
  CHECK(file_text(o.trash() / "notes" / "keep.txt") == "not a day");
  CHECK(file_text(o.n.share / "kept.jpg") == "kept");  // the folder itself: never
  // Nothing left: nothing to do.
  gone = o.ask(trash_verb("trash_empty"));
  REQUIRE(gone);
  CHECK(gone->integer("count") == 0);
  CHECK(gone->integer("days") == 0);
  // A folder with no trash at all lists none.
  fs::remove_all(o.trash());
  listed = o.ask(trash_verb("trash_list"));
  REQUIRE(listed);
  CHECK(listed->integer("count") == 0);
}

TEST_CASE("serve trash: serve.json keeps the automatic emptying, off when left out", "[phone-pairing][serve-trash]") {
  serve::config c;
  c.port = 7878;
  c.roots = {{"0123456789abcdef", "Photos", "/photos"}};
  CHECK(serve::config_json(c).find("trash_days") == std::string::npos);  // off: left out, as before it existed
  CHECK(serve::parse_config(serve::config_json(c))->trash_days == 0);
  c.trash_days = 365;
  const auto back = serve::parse_config(serve::config_json(c));
  REQUIRE(back);
  CHECK(back->trash_days == 365);
  CHECK_FALSE(serve::parse_config(R"({"port":1,"roots":[{"id":"0123456789abcdef","label":"a","path":"/a"}],"trash_days":-1})"));
  CHECK_FALSE(serve::parse_config(R"({"port":1,"roots":[{"id":"0123456789abcdef","label":"a","path":"/a"}],"trash_days":"30"})"));
}

TEST_CASE("serve trash: the owner's automatic emptying deletes old days at start and once a day, never when off",
          "[phone-pairing][serve-trash]") {
  trash_owner o;
  constexpr std::int64_t kDay = 86400;
  o.n.fake_now = 1797249600;  // 2026-12-14 12:00 UTC on the service's clock
  // The service deletes on its own thread while this looks. On Windows a folder being removed
  // is "delete pending" until the last handle on it closes, and asking about it then fails with
  // access denied: the throwing fs::exists turned that into a failed CHECK (msvc Release,
  // 2026-12-18). Any answer but "not there" means not gone yet.
  const auto gone_soon = [](const fs::path& p) {
    const auto absent = [&] {
      std::error_code ec;
      return !fs::exists(p, ec) && !ec;
    };
    for (int i = 0; i < 500 && !absent(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return absent();
  };
  put_file(o.trash() / "2026-12-14" / "today.jpg", "t");
  put_file(o.trash() / "2026-11-20" / "recent.jpg", "r");  // 24 days
  put_file(o.trash() / "2026-09-01" / "old.jpg", "o");     // 104 days
  put_file(o.trash() / "2025-10-01" / "older.jpg", "o");   // 439 days
  auto roots = o.ask("{\"do\":\"roots\"}");
  REQUIRE(roots);
  CHECK(roots->integer("trash_days") == 0);  // off by default

  // Turning it on needs the unlock, and only the owner's choices are taken.
  std::string refusal;
  serve::end_code code{};
  CHECK_FALSE(o.ask("{\"do\":\"set_trash_days\",\"days\":90}", &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  o.unlock();
  for (const char* bad : {"7", "-30", "\"90\"", "null"}) {
    CHECK_FALSE(o.ask(std::string("{\"do\":\"set_trash_days\",\"days\":") + bad + "}", &refusal, &code));
    CHECK(code == serve::end_code::bad_request);
  }
  REQUIRE(o.ask("{\"do\":\"set_trash_days\",\"days\":90}"));
  {
    std::lock_guard lock(o.n.saved_m);
    REQUIRE_FALSE(o.n.saved.empty());
    CHECK(o.n.saved.back().trash_days == 90);  // into serve.json
  }
  roots = o.ask("{\"do\":\"roots\"}");
  REQUIRE(roots);
  CHECK(roots->integer("trash_days") == 90);
  // Applied at once: the days 90 or more old go, the newer ones stay.
  CHECK(gone_soon(o.trash() / "2026-09-01"));
  CHECK(gone_soon(o.trash() / "2025-10-01"));
  CHECK(fs::exists(o.trash() / "2026-11-20" / "recent.jpg"));
  CHECK(fs::exists(o.trash() / "2026-12-14" / "today.jpg"));

  // At the service's start, with the setting it keeps.
  o.s.reset();
  o.n.srv.reset();
  put_file(o.trash() / "2026-09-10" / "a.jpg", "a");
  o.n.trash_days = 90;
  o.n.trash_check_ms = 20;
  o.n.start();
  CHECK(gone_soon(o.trash() / "2026-09-10"));
  // Then at most once a day: an old day put there the same day waits for the next.
  put_file(o.trash() / "2026-09-11" / "b.jpg", "b");
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(fs::exists(o.trash() / "2026-09-11" / "b.jpg"));
  o.n.fake_now = 1797249600 + kDay;
  CHECK(gone_soon(o.trash() / "2026-09-11"));
  CHECK(fs::exists(o.trash() / "2026-11-20" / "recent.jpg"));  // 25 days: kept

  // Off: nothing goes, however old.
  auto c = o.m.session();
  REQUIRE(c);
  o.s = std::move(*c);
  o.unlock();
  REQUIRE(o.ask("{\"do\":\"set_trash_days\",\"days\":0}"));
  put_file(o.trash() / "2025-01-01" / "c.jpg", "c");
  o.n.fake_now = 1797249600 + 2 * kDay;
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(fs::exists(o.trash() / "2025-01-01" / "c.jpg"));
}

TEST_CASE("serve trash: the owner's session behind the passphrase, or an unlocked computer; nobody else",
          "[phone-pairing][serve-trash][remote-admin]") {
  trash_owner o;
  put_file(o.trash() / "2026-12-01" / "a.jpg", "a");
  // The owner's own session, not unlocked: it may look, but not put back or empty.
  std::string refusal;
  CHECK(o.ask(trash_verb("trash_list")));
  CHECK_FALSE(o.ask(restore_verb("2026-12-01", "a.jpg"), &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  CHECK_FALSE(o.ask(trash_verb("trash_empty"), &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  CHECK(file_text(o.trash() / "2026-12-01" / "a.jpg") == "a");

  // A computer paired for good: nothing until it unlocks, reading included.
  o.unlock();
  REQUIRE(o.s->admin("{\"do\":\"pair_code\",\"code\":\"" + std::string(32, 'd') + "\",\"ttl_ms\":60000}"));
  serve::client::options co;
  co.access_key = o.n.access;
  co.device_key = random_key();
  co.service_key = o.n.identity;
  co.id = "cccccccccccccccc";
  co.device_name = "MacBook";
  co.device_kind = serve::kDeviceDesktop;
  co.pair_code = std::string(32, 'd');
  co.ops = serve::kAllOps | serve::kChangeOps | serve::kAdminOp;
  auto mac = serve::client::open(o.n.connect(), co);
  REQUIRE(mac);
  CHECK(((*mac)->caps().ops & serve::kAdminOp) != 0);
  CHECK((*mac)->caps().role != "admin");
  for (const auto& r : {trash_verb("trash_list"), restore_verb("2026-12-01", "a.jpg"), trash_verb("trash_empty")}) {
    CHECK_FALSE((*mac)->admin(r, nullptr, &refusal));
    CHECK(why_in(refusal) == "needs-unlock");
  }
  CHECK(file_text(o.trash() / "2026-12-01" / "a.jpg") == "a");
  REQUIRE((*mac)->unlock(o.pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  CHECK((*mac)->admin(trash_verb("trash_list")));
  CHECK((*mac)->admin(restore_verb("2026-12-01", "a.jpg")));
  CHECK(file_text(o.n.share / "a.jpg") == "a");

  // A phone that changes files: never offered the verbs, so refused outright.
  REQUIRE(o.s->admin("{\"do\":\"pair_code\",\"code\":\"" + std::string(32, 'e') + "\",\"ttl_ms\":60000}"));
  auto phone = change_phone(o.n, std::string(32, 'e'));
  CHECK((phone->caps().ops & serve::kAdminOp) == 0);
  auto refused = phone->admin(trash_verb("trash_empty"));
  REQUIRE_FALSE(refused);
  CHECK(refused.error() == mv::status::permission_denied);
}

TEST_CASE("phone pairing: the owner adds and removes named folders", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  const fs::path video = n.dir.root() / "video";
  fs::create_directories(video);
  put_file(video / "clip.txt", "hello");

  auto id = mac.d->add_root("Video", utf8(video));
  REQUIRE(id);
  auto roots = mac.d->roots();
  REQUIRE(roots);
  REQUIRE(roots->size() == 3);

  auto p = mac.d->start_pairing();
  REQUIRE(p);
  const key32 phone = random_key();
  auto c = n.phone(phone, p->code);
  REQUIRE(c);
  auto seen = (*c)->roots();
  REQUIRE(seen);
  CHECK(seen->size() == 3);
  CHECK(read_whole(**c, *id, "clip.txt") == "hello");

  // Taking it away ends what was using it, and it is gone for the next session.
  REQUIRE(mac.d->remove_root(*id));
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  while (!(*c)->closed() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK((*c)->closed());
  auto next = n.phone(phone);
  REQUIRE(next);
  mv::driftwire::serve::end_code code = serve::end_code::ok;
  CHECK_FALSE((*next)->stat(*id, "clip.txt", &code));
  CHECK(code == serve::end_code::refused);

  // A folder that is not there is refused, and the last one cannot go.
  CHECK_FALSE(mac.d->add_root("Nope", utf8(n.dir.root() / "missing")));
  CHECK_FALSE(mac.d->add_root("Relative", "some/where"));
  auto left = mac.d->roots();
  REQUIRE(left);
  for (std::size_t i = 0; i + 1 < left->size(); ++i) REQUIRE(mac.d->remove_root((*left)[i].id));
  CHECK_FALSE(mac.d->remove_root(left->back().id));
}

// ---- revoking on both sides -------------------------------------------------------------------

namespace {

struct paired_setup {
  nas n;
  desktop mac;
  scratch_dir cat{"phone_nearby"};
  key32 phone = random_key();
  paired_setup() {
    REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
    auto p = mac.d->start_pairing();
    REQUIRE(p);
    REQUIRE(n.phone(phone, p->code));
    REQUIRE(mac.d->refresh_devices());
    put_file(cat.root() / "current.json", "{\"generation\":5}");
    std::string big(3'000'000, '\0');
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>(i * 197 >> 3);
    put_file(cat.root() / "gen/000005/catalog.db", big);
    REQUIRE(mac.d->start_nearby(utf8(cat.root()), "lib-1"));
    REQUIRE(mac.d->nearby_port() != 0);
  }
  serve::client::options nearby_options(const key32& device) const {
    serve::client::options o;
    o.access_key = n.access;
    o.device_key = device;
    o.id = "bbbbbbbbbbbbbbbb";
    o.name = "phone";
    return o;
  }
  std::shared_ptr<sp::link> nearby_link() const {
    auto l = sp::net::connect({"::1", mac.d->nearby_port()}, 3000);
    REQUIRE(l);
    return std::shared_ptr<sp::link>(std::move(*l));
  }
  std::unique_ptr<serve::client> nearby(const key32& device) const {
    auto c = serve::client::open(nearby_link(), nearby_options(device));
    REQUIRE(c);
    return std::move(*c);
  }
  std::string catalogue_root(serve::client& c) const {
    auto r = c.roots();
    REQUIRE(r);
    REQUIRE(r->size() == 1);
    CHECK((*r)[0].label == serve::kCatalogueLabel);
    return (*r)[0].id;
  }
};

}  // namespace

TEST_CASE("phone pairing: revoking removes a phone from the service and the Mac", "[phone-pairing]") {
  paired_setup s;
  auto live_nas = s.n.phone(s.phone);
  REQUIRE(live_nas);
  auto live_nearby = s.nearby(s.phone);

  REQUIRE(s.mac.d->revoke(public_of(s.phone)));
  CHECK(s.mac.d->devices().empty());
  CHECK_FALSE(s.n.has_device(s.phone));

  // Both running sessions are cut, within the service's recheck.
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
  while ((!(*live_nas)->closed() || !live_nearby->closed()) && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK((*live_nas)->closed());
  CHECK(live_nearby->closed());

  // And neither takes it back.
  serve::refusal why = serve::refusal::none;
  CHECK_FALSE(s.n.phone(s.phone, {}, &why));
  CHECK(why == serve::refusal::not_paired);
  why = serve::refusal::none;
  CHECK_FALSE(serve::client::open(s.nearby_link(), s.nearby_options(s.phone), &why));
  CHECK(why == serve::refusal::not_paired);
}

TEST_CASE("phone pairing: a revoke made while the NAS is away reaches it later", "[phone-pairing]") {
  paired_setup s;
  const std::string address = s.n.local();
  s.n.srv->stop();
  const auto r = s.mac.d->revoke(public_of(s.phone));
  REQUIRE_FALSE(r);
  CHECK(r.error() == mv::status::io);
  CHECK(s.mac.d->devices().empty());  // this desktop stops serving it at once
  CHECK(s.n.has_device(s.phone));

  s.n.start();
  auto svc = s.mac.d->service();
  REQUIRE(svc);
  // The service came back on another port in this test.
  (void)address;
  // Its owner claiming again is answered with the same keys (and the new address kept).
  REQUIRE(s.mac.d->claim(utf8(s.n.share), s.n.local(), ""));
  REQUIRE(s.mac.d->set_local(s.n.local()));
  auto list = s.mac.d->refresh_devices();
  REQUIRE(list);
  CHECK(list->empty());
  CHECK_FALSE(s.n.has_device(s.phone));
}

// ---- nearby ----------------------------------------------------------------------------------

TEST_CASE("phone pairing: a paired phone reads the newest generation nearby with no Accept", "[phone-pairing]") {
  paired_setup s;
  auto c = s.nearby(s.phone);
  const std::string root = s.catalogue_root(*c);
  CHECK(read_whole(*c, root, "current.json") == "{\"generation\":5}");
  auto st = c->stat(root, "gen/000005/catalog.db");
  REQUIRE(st);
  CHECK(st->size == 3'000'000);
  CHECK(read_whole(*c, root, "gen/000005/catalog.db").size() == 3'000'000);
}

TEST_CASE("phone pairing: a stranger, or a phone without the key, gets nothing nearby", "[phone-pairing]") {
  paired_setup s;
  serve::refusal why = serve::refusal::none;
  CHECK_FALSE(serve::client::open(s.nearby_link(), s.nearby_options(random_key()), &why));
  CHECK(why == serve::refusal::not_paired);
  auto o = s.nearby_options(s.phone);
  o.access_key = random_key();
  CHECK_FALSE(serve::client::open(s.nearby_link(), o));
}

TEST_CASE("phone pairing: a nearby transfer cut halfway resumes where it stopped", "[phone-pairing]") {
  paired_setup s;
  const std::string want = [&] {
    std::ifstream f(s.cat.root() / "gen/000005/catalog.db", std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  }();

  std::string got;
  {
    auto l = s.nearby_link();
    auto c = serve::client::open(l, s.nearby_options(s.phone));
    REQUIRE(c);
    const std::string root = s.catalogue_root(**c);
    auto rs = (*c)->read_range(root, "gen/000005/catalog.db", 0, UINT64_MAX, 256 * 1024);
    REQUIRE(rs);
    while (got.size() < want.size() / 2) {
      auto n = (*rs)->next(8000);
      REQUIRE(n);
      REQUIRE(*n);
      got.append(reinterpret_cast<const char*>((*n)->bytes.data()), (*n)->bytes.size());
    }
    l->shutdown();  // the Wi-Fi drops
    for (;;) {
      auto n = (*rs)->next(2000);
      if (!n || !*n) break;
      got.append(reinterpret_cast<const char*>((*n)->bytes.data()), (*n)->bytes.size());
    }
  }
  REQUIRE(got.size() < want.size());

  auto c = s.nearby(s.phone);
  const std::string root = s.catalogue_root(*c);
  got += read_whole(*c, root, "gen/000005/catalog.db", got.size());
  CHECK(got.size() == want.size());
  CHECK(got == want);
}

TEST_CASE("phone pairing: the nearby service closes anyone not on this network", "[phone-pairing]") {
  nas n;
  scratch_dir dir{"phone_lan"};
  auto store = folder_store(dir.root() / "secrets");
  desk::desk::options o;
  o.store = store.get();
  o.nearby_loopback = true;
  o.advertise = false;
  o.own_network = [](const sp::net::address&) { return false; };
  desk::desk d(std::move(o));
  REQUIRE(d.claim(utf8(n.share), n.local(), ""));
  const key32 phone = random_key();
  auto p = d.start_pairing();
  REQUIRE(p);
  REQUIRE(n.phone(phone, p->code));
  REQUIRE(d.refresh_devices());
  put_file(dir.root() / "cat/current.json", "{}");
  REQUIRE(d.start_nearby(utf8(dir.root() / "cat"), "lib-1"));
  serve::client::options c;
  c.access_key = n.access;
  c.device_key = phone;
  auto l = sp::net::connect({"::1", d.nearby_port()}, 3000);
  REQUIRE(l);
  CHECK_FALSE(serve::client::open(std::shared_ptr<sp::link>(std::move(*l)), c));
  auto st = d.nearby_stats();
  REQUIRE(st);
  CHECK(st->sessions == 0);
}

// ---- small pure pieces ------------------------------------------------------------------------

TEST_CASE("phone pairing: the check code is the shared one, over every field that decides trust", "[phone-pairing]") {
  key32 pub, id, access;
  for (std::size_t i = 0; i < 32; ++i) {
    pub[i] = static_cast<std::uint8_t>(i);
    id[i] = static_cast<std::uint8_t>(0x40 + i);
    access[i] = static_cast<std::uint8_t>(0x80 + i);
  }
  // Computed apart from this code (Python's hashlib), and the phone checks the same vector.
  const std::string code = mv::driftwire::pairing_check("lib-1", pub, id, access);
  CHECK(code == "4M00-H4RW-ERX1-DFY2");
  auto flip = [](key32 k) {
    k[31] ^= 1;
    return k;
  };
  CHECK(mv::driftwire::pairing_check("lib-2", pub, id, access) != code);
  CHECK(mv::driftwire::pairing_check("lib-1", flip(pub), id, access) != code);
  CHECK(mv::driftwire::pairing_check("lib-1", pub, flip(id), access) != code);
  CHECK(mv::driftwire::pairing_check("lib-1", pub, id, flip(access)) != code);
}

TEST_CASE("phone pairing: the route gives the check code for the service it claimed", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  key32 publisher;
  randombytes_buf(publisher.data(), publisher.size());
  const std::string request = "{\"library_id\":\"lib-1\",\"publisher_key\":\"" + sp::key_hex(publisher) + "\"}";
  auto r = desk::route_request(*mac.d, "phone", "pair", request);
  REQUIRE(r);
  const auto doc = mv::json::parse(*r, 4);
  REQUIRE(doc);
  CHECK(*doc->str("check") == mv::driftwire::pairing_check("lib-1", publisher, n.identity, n.access));
}

TEST_CASE("phone pairing: addresses a phone could never reach are named", "[phone-pairing]") {
  const auto a = [](const char* text) {
    auto v = sp::net::parse_address(text);
    REQUIRE(v);
    return *v;
  };
  using w = desk::address_warning;
  std::vector<sp::net::address> none;
  CHECK(desk::classify_addresses(none) == w::unresolved);
  CHECK(desk::classify_addresses(std::vector{a("192.168.1.10")}) == w::private_range);
  CHECK(desk::classify_addresses(std::vector{a("10.0.0.2")}) == w::private_range);
  CHECK(desk::classify_addresses(std::vector{a("fd12::1")}) == w::private_range);
  CHECK(desk::classify_addresses(std::vector{a("100.64.3.1")}) == w::carrier_nat);
  CHECK(desk::classify_addresses(std::vector{a("100.127.255.254")}) == w::carrier_nat);
  CHECK(desk::classify_addresses(std::vector{a("8.8.8.8")}) == w::none);
  CHECK(desk::classify_addresses(std::vector{a("2001:4860:4860::8888")}) == w::none);
  // A public IPv6 beside a carrier IPv4 is reachable for a phone that has IPv6.
  CHECK(desk::classify_addresses(std::vector{a("100.64.3.1"), a("2001:4860:4860::8888")}) == w::none);
  CHECK(desk::classify_addresses(std::vector{a("100.64.3.1"), a("192.168.1.1")}) == w::carrier_nat);
}

TEST_CASE("phone pairing: host and port are read strictly", "[phone-pairing]") {
  CHECK(desk::split_host_port("nas.local:7878") == std::pair<std::string, std::uint16_t>{"nas.local", 7878});
  CHECK(desk::split_host_port("[2001:db8::1]:80") == std::pair<std::string, std::uint16_t>{"2001:db8::1", 80});
  for (const char* bad : {"", "nas.local", "nas.local:", ":80", "nas:0", "nas:70000", "2001:db8::1", "[::1]", "a b:1", "nas:80x"}) {
    INFO(bad);
    CHECK_FALSE(desk::split_host_port(bad));
  }
}

TEST_CASE("phone pairing: only the phone link can use the route", "[phone-pairing]") {
  scratch_dir dir{"phone_route"};
  auto store = folder_store(dir.root() / "secrets");
  desk::desk::options o;
  o.store = store.get();
  o.advertise = false;
  desk::desk d(std::move(o));
  auto stranger = desk::route_request(d, "someone-elses-addon", "status", "{}");
  REQUIRE_FALSE(stranger);
  CHECK(stranger.error() == mv::status::permission_denied);
  auto unknown = desk::route_request(d, "phone", "no-such-method", "{}");
  REQUIRE_FALSE(unknown);
  CHECK(unknown.error() == mv::status::not_found);
  auto ok = desk::route_request(d, "phone", "status", "{}");
  REQUIRE(ok);
  const auto doc = mv::json::parse(*ok, 4);
  REQUIRE(doc);
  CHECK(doc->boolean("claimed") == false);
  // Nothing about the access key leaves except on a request for a code.
  CHECK(ok->find("access_key") == std::string::npos);
}

#if defined(__APPLE__)
TEST_CASE("phone pairing: the nearby service is findable by Bonjour", "[phone-pairing-bonjour]") {
  // The system's own mDNSResponder, on this machine's link: no DHT, no router.
  auto reg = mv::driftwire::advert::publish(54321, {{"v", "1"}, {"lib", "0011223344556677"}});
  REQUIRE(reg);
  struct found_t {
    bool seen = false;
  } found;
  DNSServiceRef ref = nullptr;
  REQUIRE(DNSServiceBrowse(&ref, 0, 0, mv::driftwire::advert::kServiceType, nullptr,
                           [](DNSServiceRef, DNSServiceFlags, uint32_t, DNSServiceErrorType e, const char*, const char*,
                              const char*, void* ctx) {
                             if (e == kDNSServiceErr_NoError) static_cast<found_t*>(ctx)->seen = true;
                           },
                           &found) == kDNSServiceErr_NoError);
  const int fd = DNSServiceRefSockFD(ref);
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!found.seen && std::chrono::steady_clock::now() < until) {
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, 200) > 0) REQUIRE(DNSServiceProcessResult(ref) == kDNSServiceErr_NoError);
  }
  DNSServiceRefDeallocate(ref);
  CHECK(found.seen);
}
#endif

#if !defined(_WIN32)
#include <signal.h>
#include <sys/stat.h>

TEST_CASE("phone pairing: the real program is claimed, keeps it across a restart, and can be disowned", "[phone-pairing]") {
  scratch_dir s("phone_pairing_cli");
  const fs::path data = s.root() / "svc";
  const fs::path share = s.root() / "share";
  fs::create_directories(data);
  fs::create_directories(share);
  {
    std::ofstream f(data / "serve.json", std::ios::binary);
    f << R"({"port":0,"name":"CLI","roots":[{"id":"cccccccccccccccc","label":"Lib","path":")" << utf8(share) << R"("}]})";
  }
  const std::string program = MV_DRIFTWIRE_CLI_TEST_PATH;
  const auto run_line = [&](const std::string& rest, bool ok = true) {
    FILE* p = popen(("'" + program + "' serve --test-data '" + utf8(data) + "' " + rest + " </dev/null 2>&1").c_str(), "r");
    REQUIRE(p);
    std::string out;
    char buf[256];
    while (fgets(buf, sizeof buf, p)) out += buf;
    CHECK((pclose(p) == 0) == ok);
    return out;
  };
  (void)run_line("init --no-passphrase");

  struct running {
    FILE* p = nullptr;
    int pid = 0;
    std::uint16_t port = 0;
    ~running() {
      if (pid > 0) (void)::kill(pid, SIGKILL);
      if (p) (void)pclose(p);
    }
  };
  const auto start = [&](running& r) {
    r.p = popen(("sh -c 'echo $$; exec \"$0\" \"$@\"' '" + program + "' serve --test-loopback --test-data '" + utf8(data) + "' </dev/null").c_str(), "r");
    REQUIRE(r.p);
    char line[256];
    REQUIRE(fgets(line, sizeof line, r.p));
    r.pid = std::atoi(line);
    REQUIRE(fgets(line, sizeof line, r.p));
    const std::string listening = line;
    REQUIRE(listening.find("listening on port") != std::string::npos);
    r.port = static_cast<std::uint16_t>(std::atoi(listening.substr(listening.rfind(' ') + 1).c_str()));
  };

  desktop mac;
  {
    running r;
    start(r);
    REQUIRE(mac.d->claim(utf8(share), "[::1]:" + std::to_string(r.port), ""));
    CHECK_FALSE(fs::exists(share / serve::kClaimProofFile));
    auto roots = mac.d->roots();
    REQUIRE(roots);
    CHECK(roots->size() == 2);
  }
  // Written to serve.json, this user's alone, so it survives the restart.
  {
    struct stat st{};
    REQUIRE(::stat(utf8(data / "serve.json").c_str(), &st) == 0);
    CHECK((st.st_mode & 077) == 0);
  }
  {
    running r;
    start(r);
    REQUIRE(mac.d->set_local("[::1]:" + std::to_string(r.port)));
    auto roots = mac.d->roots();
    REQUIRE(roots);
    CHECK(roots->size() == 2);
    // A second desktop still cannot take it.
    desktop other("Other");
    CHECK(other.d->claim(utf8(share), "[::1]:" + std::to_string(r.port), "").error() == mv::status::permission_denied);
    mac.d->release();
  }
  CHECK(run_line("disown").find("disowned") != std::string::npos);
  CHECK(run_line("disown", false).find("no owner") != std::string::npos);
  {
    running r;
    start(r);
    desktop next("Next");
    CHECK(next.d->claim(utf8(share), "[::1]:" + std::to_string(r.port), ""));
  }
}
#endif

// ---- backup folders (phone backup, 1.1) -------------------------------------------------------

TEST_CASE("phone pairing: the owner adds a backup folder, and changes its limit and reserve", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  const fs::path backup = n.dir.root() / "phone-backup";
  fs::create_directories(backup);
  put_file(backup / "already.jpg", std::string(1000, 'x'));

  auto id = mac.d->add_root("Phone backup", utf8(backup), mv::driftwire::desk::backup_sizes{1u << 20, 0});
  REQUIRE(id);
  auto roots = mac.d->roots();
  REQUIRE(roots);
  const auto row = std::find_if(roots->begin(), roots->end(), [&](const auto& r) { return r.id == *id; });
  REQUIRE(row != roots->end());
  CHECK(row->backup);
  CHECK(row->limit == (1u << 20));
  CHECK(row->used >= 1000);

  auto p = mac.d->start_pairing();
  REQUIRE(p);
  const key32 phone = random_key();
  REQUIRE(n.phone(phone, p->code));
  serve::client::options o;
  o.access_key = n.access;
  o.device_key = phone;
  o.service_key = n.identity;
  o.id = "cccccccccccccccc";
  o.ops = serve::kAllOps | serve::kWriteOp;
  auto c = serve::client::open(n.connect(), o);
  REQUIRE(c);
  const std::string photo(600 * 1024, 'p');
  const std::string hash =
      mv::io::hash_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(photo.data()), photo.size())).hex();
  const serve::client::read_fn read = [&](std::uint64_t at, std::span<std::uint8_t> into) -> mv::result<std::size_t> {
    const std::size_t k = std::min<std::size_t>(into.size(), photo.size() - static_cast<std::size_t>(at));
    std::memcpy(into.data(), photo.data() + at, k);
    return k;
  };
  serve::client::write_refused why;
  REQUIRE((*c)->write(*id, "2026/11/a.jpg", photo.size(), hash, 0, read, {}, nullptr, &why));
  // A second one would pass the limit: refused. The owner raises it: taken.
  CHECK_FALSE((*c)->write(*id, "2026/11/b.jpg", photo.size(), hash, 0, read, {}, nullptr, &why));
  CHECK(why.why == serve::kWhyLimit);
  REQUIRE(mac.d->set_backup(*id, {8u << 20, 0}));
  auto again = (*c)->write(*id, "2026/11/b.jpg", photo.size(), hash, 0, read, {}, nullptr, &why);
  REQUIRE(again);
  CHECK(again->name == "2026/11/b.jpg");
  // Back to 1 MB: refused again. No limit, as Phone access's link sends it: taken, past any limit.
  REQUIRE(mac.d->set_backup(*id, {1u << 20, 0}));
  CHECK_FALSE((*c)->write(*id, "2026/11/c.jpg", photo.size(), hash, 0, read, {}, nullptr, &why));
  CHECK(why.why == serve::kWhyLimit);
  REQUIRE(desk::route_request(*mac.d, "phone", "set_backup",
                              R"({"id":")" + *id + R"(","limit":9223372036854775807,"reserve":0})"));
  REQUIRE((*c)->write(*id, "2026/11/c.jpg", photo.size(), hash, 0, read, {}, nullptr, &why));
  roots = mac.d->roots();
  REQUIRE(roots);
  const auto unlimited = std::find_if(roots->begin(), roots->end(), [&](const auto& r) { return r.id == *id; });
  REQUIRE(unlimited != roots->end());
  CHECK(serve::no_limit(unlimited->limit));
  // The catalogue is never a backup folder.
  roots = mac.d->roots();
  REQUIRE(roots);
  const auto cat = std::find_if(roots->begin(), roots->end(), [](const auto& r) { return r.label == "Catalogue"; });
  REQUIRE(cat != roots->end());
  CHECK_FALSE(mac.d->set_backup(cat->id, {1u << 20, 0}));
}

// ---- Phone access in the app (docs/plans/phone-in-the-app.md) --------------------------------

namespace {

// The JSON inside a pairing QR (catalog::pair_url).
std::string qr_payload(const std::string& url) {
  const std::string prefix = "mediaviewer://pair#";
  REQUIRE(url.starts_with(prefix));
  std::string out(url.size(), '\0');
  std::size_t len = 0;
  REQUIRE(sodium_base642bin(reinterpret_cast<unsigned char*>(out.data()), out.size(), url.data() + prefix.size(),
                            url.size() - prefix.size(), nullptr, &len, nullptr,
                            sodium_base64_VARIANT_URLSAFE_NO_PADDING) == 0);
  out.resize(len);
  return out;
}

// The app's link over a desktop's desk, with no Local search (no source).
struct app_link {
  scratch_dir dir{"phone_link"};
  std::unique_ptr<sp::secrets::store> keys = folder_store(dir.root() / "keys");
  std::unique_ptr<mv::phone::link> l;
  explicit app_link(desktop& mac) {
    mv::phone::link::options o;
    o.data_dir = utf8(dir.root() / "phone");
    o.key_store = [this]() { return sp::secrets::file_store(utf8(dir.root() / "keys")); };
    o.route = [&mac](const char* method, const std::string& json) {
      return desk::route_request(*mac.d, "phone", method, json);
    };
    o.tick_s = 3600;
    l = std::make_unique<mv::phone::link>(std::move(o));
  }
  // The state once the queue is empty.
  mv::json::value done() {
    mv::json::value v;
    REQUIRE(eventually([&] {
      auto t = mv::json::parse(l->state_json(), 6);
      if (!t || !t->str("busy") || !t->str("busy")->empty()) return false;
      v = *t;
      return true;
    }));
    return v;
  }
  mv::json::value ask(const std::string& request) {
    REQUIRE(l->request(request));
    return done();
  }
};

}  // namespace

TEST_CASE("phone pairing: with no Local search a library is set up, claimed, paired and revoked", "[phone-pairing]") {
  nas n;
  desktop mac;
  app_link app(mac);

  // Choosing the folder starts the library on the share: nothing indexed yet.
  mv::json::writer f;
  f.begin_object().key("do").string("folder").key("path").string(utf8(n.share)).end_object();
  auto v = app.ask(f.str());
  CHECK(*v.str("error") == "");
  CHECK(*v.str("folder") == utf8(n.share));
  CHECK(*v.str("library_name") == "share");
  CHECK(v.boolean("local_search") == false);
  auto lib = mv::ai::catalog::read_library(utf8(n.share));
  REQUIRE(lib);
  CHECK(lib->library_id.size() == 32);
  CHECK_FALSE(fs::exists(n.share / ".mediaviewer" / "current.json"));  // no catalogue: the phone browses

  mv::json::writer c;
  c.begin_object().key("do").string("claim").key("local").string(n.local()).key("public").string("").end_object();
  v = app.ask(c.str());
  CHECK(*v.str("error") == "");
  CHECK(v.boolean("claimed") == true);
  REQUIRE(v.find("folders")->a.size() == 2);  // the share and the catalogue's own folder

  v = app.ask("{\"do\":\"pair\"}");
  REQUIRE(*v.str("error") == "");
  const auto qr = mv::json::parse(qr_payload(*v.str("qr")), 4);
  REQUIRE(qr);
  CHECK(*qr->str("library_id") == lib->library_id);
  CHECK(*qr->str("publisher_key") == lib->public_key);
  CHECK_FALSE(v.str("qr_fingerprint")->empty());

  // The phone redeems the code and lists the named folders.
  const key32 phone = random_key();
  auto client = n.phone(phone, *qr->str("code"));
  REQUIRE(client);
  CHECK(n.has_device(phone));
  auto roots = (*client)->roots();
  REQUIRE(roots);
  CHECK(roots->size() == 2);
  (*client)->close();
  // The card hears of it at its next look (every two seconds under a code).
  REQUIRE(eventually([&] {
    auto t = mv::json::parse(app.l->state_json(), 6);
    return t && !t->find("added")->a.empty();
  }));

  // Remove: the NAS refuses it from then on.
  mv::json::writer r;
  r.begin_object().key("do").string("revoke").key("key").string(mv::driftwire::key_hex(public_of(phone))).end_object();
  v = app.ask(r.str());
  CHECK(*v.str("error") == "");
  CHECK(v.find("devices")->a.empty());
  serve::refusal why{};
  CHECK_FALSE(n.phone(phone, {}, &why));
}

TEST_CASE("phone pairing: the publisher key is copied once from Local search's store", "[phone-pairing]") {
  scratch_dir dir{"phone_key"};
  auto now = folder_store(dir.root() / "now");
  auto before = folder_store(dir.root() / "before");
  namespace catalog = mv::ai::catalog;
  // Nothing anywhere, not asked to make one.
  auto none = catalog::publisher_key(now.get(), before.get(), false);
  REQUIRE_FALSE(none);
  CHECK(none.error() == mv::status::not_found);
  // A library Local search published: its key comes over and is gone from there.
  const auto old = catalog::make_keypair().second;
  REQUIRE(before->put(catalog::kPublisherKeyName, old));
  auto got = catalog::publisher_key(now.get(), before.get(), false);
  REQUIRE(got);
  CHECK(*got == old);
  CHECK(now->get(catalog::kPublisherKeyName) == old);
  CHECK(before->get(catalog::kPublisherKeyName) == old);  // left: a Local search from before reads it there
  // And it stays the same key from then on.
  CHECK(*catalog::publisher_key(now.get(), before.get(), true) == old);
  // No store at all.
  CHECK(catalog::publisher_key(nullptr, before.get(), true).error() == mv::status::unsupported_format);
}

TEST_CASE("phone pairing: a library is started once and never over another", "[phone-pairing]") {
  scratch_dir dir{"phone_start"};
  namespace catalog = mv::ai::catalog;
  const fs::path share = dir.root() / "share";
  fs::create_directories(share);
  const auto mine = catalog::public_of(catalog::make_keypair().second);
  const auto theirs = catalog::public_of(catalog::make_keypair().second);
  const std::string id = catalog::new_library_id();
  REQUIRE(catalog::start_library(utf8(share), id, mine));
  CHECK(catalog::start_library(utf8(share), id, mine));  // again: nothing to do
  CHECK(catalog::start_library(utf8(share), id, theirs).error() == mv::status::permission_denied);
  CHECK(catalog::start_library(utf8(share), catalog::new_library_id(), mine).error() == mv::status::permission_denied);
  auto lib = catalog::read_library(utf8(share));
  REQUIRE(lib);
  CHECK(lib->library_id == id);
  CHECK(lib->public_key == catalog::to_hex(mine));
  CHECK(catalog::start_library(utf8(dir.root() / "gone"), id, mine).error() == mv::status::io);
}

TEST_CASE("phone pairing: the desk's items move once from Driftwire's store", "[phone-pairing]") {
  scratch_dir dir{"phone_take"};
  auto from = folder_store(dir.root() / "driftwire");
  auto to = folder_store(dir.root() / "phone");
  const std::vector<std::uint8_t> a{1, 2, 3}, b{4, 5}, kept{9};
  REQUIRE(from->put(desk::kKeyName, a));
  REQUIRE(from->put(desk::kDevicesName, b));
  REQUIRE(from->put(desk::kServiceName, std::vector<std::uint8_t>{7}));
  REQUIRE(to->put(desk::kServiceName, kept));  // already here: left as it is
  desk::take_items(*from, *to);
  CHECK(to->get(desk::kKeyName) == a);
  CHECK(to->get(desk::kDevicesName) == b);
  CHECK(to->get(desk::kServiceName) == kept);
  CHECK_FALSE(from->get(desk::kKeyName));
  CHECK_FALSE(from->get(desk::kDevicesName));
  CHECK(from->get(desk::kServiceName));  // not taken: still there
}

TEST_CASE("phone pairing: with Local search loaded and nothing set up, the link does not wake", "[phone-pairing]") {
  scratch_dir dir{"phone_idle"};
  std::atomic<int> looks{0}, routes{0};
  mv::phone::link::options o;
  o.data_dir = utf8(dir.root() / "phone");
  o.key_store = [&]() { return sp::secrets::file_store(utf8(dir.root() / "keys")); };
  o.route = [&](const char*, const std::string&) -> mv::result<std::string> {
    ++routes;
    return mv::err(mv::status::io);
  };
  o.tick_s = 0.05;
  mv::phone::link l(std::move(o));
  l.resume();
  mv::phone::catalogue_source src;
  src.publish = [](const std::string&) -> mv::expected { return {}; };
  src.cancel = [] {};
  src.json = [&] {
    ++looks;
    return std::string("{\"running\":false}");  // Local search with no folder of its own
  };
  l.set_source(std::move(src));
  REQUIRE(eventually([&] { return looks.load() >= 1; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(600));  // twelve ticks' worth
  CHECK(looks.load() <= 2);  // the one look when it loaded, nothing after
  CHECK(routes.load() == 0);  // and nothing asked of the desk
}

TEST_CASE("phone pairing: a link never used starts nothing at quit", "[phone-pairing]") {
  scratch_dir dir{"phone_quit"};
  std::atomic<int> routes{0}, stores{0};
  mv::phone::link::options o;
  o.data_dir = utf8(dir.root() / "phone");
  o.key_store = [&]() {
    ++stores;
    return sp::secrets::file_store(utf8(dir.root() / "keys"));
  };
  o.route = [&](const char*, const std::string&) -> mv::result<std::string> {
    ++routes;
    return std::string("{}");
  };
  mv::phone::link l(std::move(o));
  l.stop();
  l.set_source({});  // the app's quit order (phone/app.cpp)
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(routes.load() == 0);
  CHECK(stores.load() == 0);
  CHECK_FALSE(l.request("{\"do\":\"refresh\"}"));  // stopped
}

TEST_CASE("phone pairing: the person's own relay is set from the desktop and carried in the QR", "[phone-pairing]") {
  nas n;
  desktop mac;
  app_link app(mac);
  mv::json::writer f;
  f.begin_object().key("do").string("folder").key("path").string(utf8(n.share)).end_object();
  (void)app.ask(f.str());
  mv::json::writer c;
  c.begin_object().key("do").string("claim").key("local").string(n.local()).key("public").string("").end_object();
  REQUIRE(app.ask(c.str()).boolean("claimed") == true);
  // Too short a key is refused; a real one is kept by the service, not here.
  auto v = app.ask(R"({"do":"set_relay","address":"relay.example.com:7879","key":"short"})");
  CHECK(*v.str("error") != "");
  v = app.ask(R"({"do":"set_relay","address":"relay.example.com:7879","key":"a-relay-key-long-enough-1234"})");
  CHECK(*v.str("error") == "");
  CHECK(*v.str("relay") == "relay.example.com:7879");
  CHECK(app.l->state_json().find("a-relay-key-long-enough") == std::string::npos);
  const auto kept = n.store->get(serve::kRelayKeyName);
  REQUIRE(kept);
  CHECK(std::string(kept->begin(), kept->end()) == "a-relay-key-long-enough-1234");
  v = app.ask(R"({"do":"pair"})");
  const auto qr = mv::json::parse(qr_payload(*v.str("qr")), 4);
  REQUIRE(qr);
  REQUIRE(qr->find("relay"));
  CHECK(*qr->find("relay")->str("address") == "relay.example.com:7879");
  CHECK(qr_payload(*v.str("qr")).find("a-relay-key") == std::string::npos);  // never the key
  // Cleared: the service waits nowhere, and the next QR names no relay.
  v = app.ask(R"({"do":"set_relay","address":"","key":""})");
  CHECK(*v.str("relay") == "");
  CHECK_FALSE(n.store->exists(serve::kRelayKeyName));
}

TEST_CASE("phone pairing: the NAS as a VPN host: Use as VPN, its code, and a laptop's Tunnel through it", "[phone-pairing][nas-vpn]") {
  echo_server site;  // the laptop's "site", on loopback (the test lets the NAS's relay reach it)
  nas n(false, true, site.port());
  desktop mac;
  app_link app(mac);
  mv::json::writer f;
  f.begin_object().key("do").string("folder").key("path").string(utf8(n.share)).end_object();
  (void)app.ask(f.str());
  mv::json::writer c;
  c.begin_object().key("do").string("claim").key("local").string(n.local()).key("public").string("").end_object();
  auto v = app.ask(c.str());
  REQUIRE(v.boolean("claimed") == true);
  // Offered by this service, off until the owner turns it on.
  bool offered = false;
  for (const auto& e : v.find("nas_features")->a) offered = offered || e.s == serve::kFeatureVpn;
  CHECK(offered);
  CHECK(v.integer("nas_vpn_port") == 0);
  CHECK_FALSE(v.str("relay_code"));

  v = app.ask(R"({"do":"nas_vpn","on":true})");
  INFO(*v.str("error"));
  REQUIRE(*v.str("error") == "");
  CHECK(v.integer("nas_vpn_port") == mv::driftwire::relay::kDefaultPort);  // asked for; loopback listens where the OS says
  CHECK(v.boolean("nas_vpn_running") == true);
  REQUIRE(v.str("relay_code"));
  const std::string code = *v.str("relay_code");
  // The NAS's own address, as the card has it; with the web-site look (on by default) its code.
  const bool look = mv::driftwire::tls::available();
  CHECK(code.rfind(look ? "mediaviewer://relay-tls#[::1]:" : "mediaviewer://relay#[::1]:", 0) == 0);
  // The key: in the NAS's store and the code, nowhere in serve.json.
  const auto kept = n.store->get(serve::kVpnKeyName);
  REQUIRE(kept);
  const std::string key(kept->begin(), kept->end());
  CHECK(code.ends_with("#" + key));
  {
    std::lock_guard g(n.saved_m);
    REQUIRE_FALSE(n.saved.empty());
    CHECK(n.saved.back().vpn_port == mv::driftwire::relay::kDefaultPort);
    CHECK(serve::config_json(n.saved.back()).find(key) == std::string::npos);
  }
  {
    // All traffic: every port (TCP but SMTP's, UDP), public addresses only.
    std::lock_guard g(n.vpn_seen_m);
    CHECK(n.vpn_seen_tcp == std::vector<std::uint16_t>{mv::driftwire::relay::kAnyPort});
    CHECK(n.vpn_seen_udp == std::vector<std::uint16_t>{mv::driftwire::relay::kAnyPort});
    // The web-site look on the VPN's port + 1 (never the service's own port's).
    CHECK(n.vpn_seen_port == mv::driftwire::relay::kDefaultPort);
    CHECK(n.vpn_seen_tls_port == mv::driftwire::relay::kDefaultPort + 1);
  }

  // The laptop: the code pasted (Connect to a VPN host), its Tunnel proxy, a site through the NAS.
  bool tls = false;
  const auto line = serve::parse_relay_connect_code(code, &tls);
  REQUIRE(line);
  CHECK(tls == look);
  mv::driftwire::tunnel::proxy::options po;
  // The test's relay listens on IPv4 loopback alone (net::listen(true)); a NAS's on both.
  po.relay = "127.0.0.1" + line->substr(line->find("]:") + 1);
  po.tls = tls;  // as Connect sets it from the code, on the code's port
  if (tls) po.tls_port = static_cast<std::uint16_t>(std::stoi(line->substr(line->find("]:") + 2)));
  auto proxy = mv::driftwire::tunnel::proxy::start(po);
  REQUIRE(proxy);
  bool echoed = false;
  CHECK(connect_through((*proxy)->port(), "127.0.0.1:" + std::to_string(site.port()), &echoed) ==
        "HTTP/1.1 200 Connection established");
  CHECK(echoed);
  (*proxy).reset();

  // Hidden, then asked again: the same key, the same code.
  v = app.ask(R"({"do":"host_vpn_hide"})");
  CHECK_FALSE(v.str("relay_code"));
  v = app.ask(R"({"do":"nas_vpn","on":true})");
  REQUIRE(v.str("relay_code"));
  CHECK(*v.str("relay_code") == code);

  // Off: the relay is gone, so the same line reaches nothing.
  v = app.ask(R"({"do":"nas_vpn","on":false})");
  CHECK(*v.str("error") == "");
  CHECK(v.integer("nas_vpn_port") == 0);
  CHECK(v.boolean("nas_vpn_running") == false);
  CHECK_FALSE(v.str("relay_code"));
  auto proxy2 = mv::driftwire::tunnel::proxy::start(po);
  REQUIRE(proxy2);
  CHECK(connect_through((*proxy2)->port(), "127.0.0.1:" + std::to_string(site.port())).rfind("HTTP/1.1 200", 0) != 0);
}

TEST_CASE("phone pairing: a service that doesn't offer the VPN refuses it", "[phone-pairing][nas-vpn]") {
  nas n;  // options::vpn off: as the service inside `driftwire host`, which runs its own relay
  desktop mac;
  app_link app(mac);
  mv::json::writer f;
  f.begin_object().key("do").string("folder").key("path").string(utf8(n.share)).end_object();
  (void)app.ask(f.str());
  mv::json::writer c;
  c.begin_object().key("do").string("claim").key("local").string(n.local()).key("public").string("").end_object();
  auto v = app.ask(c.str());
  REQUIRE(v.boolean("claimed") == true);
  for (const auto& e : v.find("nas_features")->a) CHECK(e.s != serve::kFeatureVpn);
  v = app.ask(R"({"do":"nas_vpn","on":true})");
  CHECK(*v.str("error") != "");
  CHECK_FALSE(v.str("relay_code"));
  CHECK_FALSE(n.store->exists(serve::kVpnKeyName));
}

// ---- phone backup as a phone's grant (docs/plans/mobile.md §10b.1, B2) ------------------------

namespace {

bool backup_write(serve::client& c, const std::string& root, const std::string& rel, serve::client::write_refused& why) {
  const std::string photo(4096, 'b');
  const std::string hash =
      mv::io::hash_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(photo.data()), photo.size())).hex();
  const serve::client::read_fn read = [&](std::uint64_t at, std::span<std::uint8_t> into) -> mv::result<std::size_t> {
    const std::size_t k = std::min<std::size_t>(into.size(), photo.size() - static_cast<std::size_t>(at));
    std::memcpy(into.data(), photo.data() + at, k);
    return k;
  };
  return c.write(root, rel, photo.size(), hash, 0, read, {}, nullptr, &why).has_value();
}

std::unique_ptr<serve::client> writer(const nas& n, const key32& device) {
  serve::client::options o;
  o.access_key = n.access;
  o.device_key = device;
  o.service_key = n.identity;
  o.id = "dddddddddddddddd";
  o.ops = serve::kAllOps | serve::kWriteOp;
  auto c = serve::client::open(n.connect(), o);
  REQUIRE(c);
  return std::move(*c);
}

}  // namespace

TEST_CASE("phone pairing: backup is a phone's grant; off stops its writes and moves it to the grants, on lets it write",
          "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  const fs::path backup = n.dir.root() / "phone-backup";
  fs::create_directories(backup);
  auto id = mac.d->add_root("Phone backup", utf8(backup), desk::backup_sizes{8u << 20, 0});
  REQUIRE(id);
  auto p = mac.d->start_pairing();
  REQUIRE(p);
  const key32 phone = random_key();
  REQUIRE(n.phone(phone, p->code));
  const key32 pub = public_of(phone);

  serve::client::write_refused why;
  {
    auto c = writer(n, phone);
    CHECK(backup_write(*c, *id, "2026/11/a.jpg", why));
  }
  // Off: a reduction, on the device key alone. The phone moves to the grants (an older NAS refuses it there).
  REQUIRE(mac.d->set_phone_backup(pub, false));
  CHECK(on_grants(n, phone));
  CHECK_FALSE(n.has_device(phone));
  auto rows = mac.d->refresh_devices();
  REQUIRE(rows);
  const auto row = std::find_if(rows->begin(), rows->end(), [&](const desk::device_row& r) { return r.key == pub; });
  REQUIRE(row != rows->end());
  CHECK_FALSE(row->backup);
  {
    auto c = writer(n, phone);
    CHECK_FALSE(backup_write(*c, *id, "2026/11/b.jpg", why));
    CHECK(why.why == serve::kWhyNotAllowed);
    auto roots = c->roots();
    REQUIRE(roots);
    const auto folder = std::find_if(roots->begin(), roots->end(), [&](const serve::root_info& r) { return r.id == *id; });
    REQUIRE(folder != roots->end());
    CHECK(folder->backup);
    CHECK_FALSE(folder->writable);
    // It still reads.
    CHECK(c->list(*id, ""));
  }
  // Extending a timed phone keeps backup off; "Until I remove it" gives it back.
  REQUIRE(mac.d->grant(pub, 3600));
  rows = mac.d->refresh_devices();
  REQUIRE(rows);
  {
    const auto r = std::find_if(rows->begin(), rows->end(), [&](const desk::device_row& x) { return x.key == pub; });
    REQUIRE(r != rows->end());
    CHECK(r->limited);
    CHECK_FALSE(r->backup);
  }
  REQUIRE(mac.d->grant(pub, 0));
  CHECK(n.has_device(phone));
  REQUIRE(mac.d->set_phone_backup(pub, false));
  CHECK(on_grants(n, phone));
  // On again: unlimited, back on the paired list, and it writes.
  REQUIRE(mac.d->set_phone_backup(pub, true));
  CHECK(n.has_device(phone));
  CHECK_FALSE(on_grants(n, phone));
  {
    auto c = writer(n, phone);
    CHECK(backup_write(*c, *id, "2026/11/c.jpg", why));
  }
}

TEST_CASE("phone pairing: a guest code's phone backs nothing up, and the grant keeps it", "[phone-pairing]") {
  // The stored forms first: a grant with backup off and no other limit is a grant; one with nothing
  // limited at all is refused; one kept before backup existed has it off for a guest, on for others.
  serve::grants::grant g;
  g.name = "Phone";
  g.key = random_key();
  g.backup = false;
  auto back = serve::grants::decode(serve::grants::encode({g}));
  REQUIRE(back);
  REQUIRE(back->size() == 1);
  CHECK_FALSE(back->front().backup);
  g.backup = true;
  CHECK_FALSE(serve::grants::decode(serve::grants::encode({g})));
  const std::string old_guest = R"({"v":1,"grants":[{"key":")" + std::string(64, 'a') +
                                R"(","name":"G","expires":5,"guest":true,"created":1}]})";
  auto old = serve::grants::decode(old_guest);
  REQUIRE(old);
  CHECK_FALSE(old->front().backup);

  nas n;
  claimer m(n);
  REQUIRE(m.claim(nullptr));
  auto owner_session = m.session();
  REQUIRE(owner_session);
  const fs::path folder = n.dir.root() / "guest-backup";
  fs::create_directories(folder);
  // Written, not pasted: a Windows path's backslashes are escapes in JSON.
  mv::json::writer add;
  add.begin_object().key("do").string("add_root").key("label").string("Phone backup").key("path").string(utf8(folder));
  add.key("backup").begin_object().key("limit").integer(8000000).key("reserve").integer(0).end_object().end_object();
  auto added = (*owner_session)->admin(add.str());
  INFO("add_root: " << (added ? std::string("ok") : std::string(mv::status_name(added.error()))));
  REQUIRE(added);
  const auto doc = mv::json::parse(*added, 4);
  REQUIRE(doc);
  const std::string root = *doc->str("id");
  const std::string code(32, 'e');
  REQUIRE((*owner_session)->admin(guest_code_request(code, 3600)));
  const key32 guest = random_key();
  REQUIRE(n.phone(guest, code, nullptr, "Guest phone"));
  auto c = writer(n, guest);
  serve::client::write_refused why;
  CHECK_FALSE(backup_write(*c, root, "x.jpg", why));
  CHECK(why.why == serve::kWhyNotAllowed);
}

// ---- This computer as the server (docs/plans/self-hosted.md slice 6) --------------------------

#if !defined(_WIN32)
#include "io/child_process.h"
#include "addons/phone/self_host.h"
#include "mobile/link_payload.h"
#include "wire/tls.h"

namespace {

// The card's setup run against the test build of the program: `host share`
// as the person's would run it, and the host itself started here on loopback
// in place of `host start-at-login on` (a test never registers a login entry).
struct this_computer {
  scratch_dir dir{"phone_self_host"};
  fs::path data = dir.root() / "driftwire";
  fs::path photos = dir.root() / "Photos";
  fs::path backup = dir.root() / "Backup";
  std::unique_ptr<mv::io::child_process> host;
  int starts = 0;
  int login_offs = 0;
  mv::phone::self_host::where where() const {
    mv::phone::self_host::where w;
    w.program = MV_DRIFTWIRE_CLI_TEST_PATH;
    w.data_dir = utf8(data);
    w.data_args = {"--test-data", utf8(data)};
    return w;
  }
  this_computer() {
    fs::create_directories(data / "host" / "serve");
    fs::create_directories(photos);
    fs::create_directories(backup);
    fs::permissions(data, fs::perms::owner_all, fs::perm_options::replace);
    fs::permissions(data / "host", fs::perms::owner_all, fs::perm_options::replace);
    fs::permissions(data / "host" / "serve", fs::perms::owner_all, fs::perm_options::replace);
    // Port 0 (the test build takes it): never the real 7878 in a test.
    std::ofstream(data / "host" / "serve" / "serve.json", std::ios::binary) << R"({"port":0,"name":"Test host","roots":[]})";
  }
  ~this_computer() {
    if (host) {
      host->close_stdin();
      host->kill();
      (void)host->wait();
    }
  }
  mv::expected start() {
    ++starts;
    if (host) return {};
    host = std::make_unique<mv::io::child_process>();
    const std::vector<std::string> args = {"host", "--test-loopback", "--test-quick", "--test-data", utf8(data)};
    return host->start(MV_DRIFTWIRE_CLI_TEST_PATH, args);
  }
};

struct host_link {
  scratch_dir dir{"phone_link_host"};
  std::unique_ptr<sp::secrets::store> keys = folder_store(dir.root() / "keys");
  std::unique_ptr<mv::phone::link> l;
  host_link(desktop& mac, this_computer& pc) {
    mv::phone::link::options o;
    o.data_dir = utf8(dir.root() / "phone");
    o.key_store = [this]() { return sp::secrets::file_store(utf8(dir.root() / "keys")); };
    o.route = [&mac](const char* method, const std::string& json) {
      return desk::route_request(*mac.d, "phone", method, json);
    };
    o.tick_s = 3600;
    o.self_host = [&pc] { return pc.where(); };
    o.start_host = [&pc](const mv::phone::self_host::where&) { return pc.start(); };
    o.login_off = [&pc](const mv::phone::self_host::where&) -> mv::expected {
      ++pc.login_offs;
      return {};
    };
    o.lan_address = [] { return std::string("::1"); };  // the test build listens on ::1 alone
    o.host_wait_ms = 20000;
    l = std::make_unique<mv::phone::link>(std::move(o));
  }
  mv::json::value done() {
    mv::json::value v;
    REQUIRE(eventually([&] {
      auto t = mv::json::parse(l->state_json(), 6);
      if (!t || !t->str("busy") || !t->str("busy")->empty()) return false;
      v = *t;
      return true;
    }, 40));
    return v;
  }
  mv::json::value ask(const std::string& request) {
    REQUIRE(l->request(request));
    return done();
  }
};

std::string setup_request(const this_computer& pc, const std::string& duckdns = {}, const std::string& token = {}) {
  mv::json::writer w;
  w.begin_object().key("do").string("host_setup").key("folders").begin_array();
  w.begin_object().key("path").string(utf8(pc.photos)).end_object();
  w.begin_object().key("path").string(utf8(pc.backup)).key("label").string("Phone backup").key("backup").boolean(true).end_object();
  w.end_array();
  if (!duckdns.empty()) w.key("duckdns").string(duckdns).key("duckdns_token").string(token);
  w.end_object();
  return w.str();
}

}  // namespace

TEST_CASE("phone pairing: This computer shares, starts, claims over loopback and shows a code", "[phone-pairing][phone-self-host]") {
  this_computer pc;
  desktop mac;
  host_link app(mac, pc);

  // Before: installed (the program is there), nothing shared, not running.
  auto v = app.ask(R"({"do":"host_status"})");
  const auto* h = v.find("host");
  REQUIRE(h);
  CHECK(h->boolean("installed") == true);
  CHECK(h->boolean("set_up") == false);
  CHECK(h->boolean("running") == false);

  v = app.ask(setup_request(pc));
  INFO(*v.str("error") << " / " << *v.str("host_said"));
  REQUIRE(*v.str("error") == "");
  CHECK(pc.starts == 1);
  CHECK(v.boolean("claimed") == true);
  CHECK(*v.str("folder") == utf8(pc.photos));  // the library is in the folder phones read
  CHECK(*v.str("host_step") == "");
  h = v.find("host");
  REQUIRE(h);
  CHECK(h->boolean("running") == true);
  CHECK(h->boolean("set_up") == true);
  const auto port = h->integer("service_port").value_or(0);
  CHECK(port > 0);
  CHECK(*h->str("name") == "Test host");
  CHECK(*v.str("local") == "[::1]:" + std::to_string(port));
  CHECK(*v.str("public") == "");
  // Both folders shared by the program, the backup one as a backup folder, plus the catalogue's.
  bool photos = false, backup = false;
  for (const auto& f : v.find("folders")->a) {
    photos = photos || *f.str("label") == "Photos";
    backup = backup || (*f.str("label") == "Phone backup" && f.boolean("backup") == true);
  }
  CHECK(photos);
  CHECK(backup);
  // The code for the first phone follows by itself, with this computer's address in it.
  REQUIRE(*v.str("qr") != "");
  const auto qr = mv::json::parse(qr_payload(*v.str("qr")), 4);
  REQUIRE(qr);
  CHECK(qr->str("code"));

  // Run again: nothing shared twice, the same host, claimed again by its owner.
  v = app.ask(R"({"do":"pair_stop"})");
  v = app.ask(setup_request(pc));
  INFO(*v.str("error") << " / " << *v.str("host_said"));
  CHECK(*v.str("error") == "");
  CHECK(v.boolean("claimed") == true);
  // Nothing shared twice: each label once. (The host's count in `state.json`
  // takes the claim's Catalogue only once the host has rewritten it, so it is
  // 2 or 3 depending on timing; the folder list is the answer itself.)
  std::vector<std::string> labels;
  for (const auto& f : v.find("folders")->a) labels.push_back(*f.str("label"));
  CHECK(std::count(labels.begin(), labels.end(), "Photos") == 1);
  CHECK(std::count(labels.begin(), labels.end(), "Phone backup") == 1);
  std::sort(labels.begin(), labels.end());
  CHECK(std::adjacent_find(labels.begin(), labels.end()) == labels.end());
  const auto counted = v.find("host")->integer("folders").value_or(0);
  CHECK((counted == 2 || counted == 3));
}

TEST_CASE("phone pairing: This computer's Stop takes it off login and stops the running host", "[phone-pairing][phone-self-host]") {
  this_computer pc;
  desktop mac;
  host_link app(mac, pc);
  auto v = app.ask(setup_request(pc));
  INFO(*v.str("error") << " / " << *v.str("host_said"));
  REQUIRE(*v.str("error") == "");
  REQUIRE(v.find("host")->boolean("running") == true);

  v = app.ask(R"({"do":"host_stop"})");
  INFO(*v.str("error") << " / " << *v.str("host_said"));
  CHECK(*v.str("error") == "");
  CHECK(pc.login_offs == 1);
  CHECK(v.find("host")->boolean("running") == false);  // `host quit` waited for it
  CHECK(v.find("host")->boolean("set_up") == true);    // its folders and pairings stay
}

TEST_CASE("phone pairing: This computer's VPN turns on and off from the card; a phone pairs and reads with it on",
          "[phone-pairing][phone-self-host]") {
  this_computer pc;
  std::ofstream(pc.photos / "a.jpg", std::ios::binary) << "jpeg bytes";
  desktop mac;
  host_link app(mac, pc);
  auto v = app.ask(setup_request(pc));
  INFO(*v.str("error") << " / " << *v.str("host_said"));
  REQUIRE(*v.str("error") == "");
  CHECK(v.find("host")->boolean("vpn") == false);
  CHECK(v.find("host")->boolean("vpn_on") == false);
  CHECK_FALSE(v.str("relay_line"));

  // On: the program's own `host vpn on`; the running host's relay takes it.
  v = app.ask(R"({"do":"host_vpn","on":true})");
  INFO(*v.str("error") << " / " << *v.str("host_said"));
  REQUIRE(*v.str("error") == "");
  const auto* h = v.find("host");
  CHECK(h->boolean("vpn") == true);
  CHECK(h->boolean("vpn_on") == true);
  const auto relay_port = h->integer("relay_port").value_or(0);
  REQUIRE(relay_port > 0);
  // The line the program printed, for the laptop: this computer's address, the port, its key. With
  // the web-site look (on by default), its code, on the look's port as the running relay listens.
  const bool look = mv::driftwire::tls::available();
  const auto port = look ? h->integer("relay_tls_port").value_or(0) : relay_port;
  REQUIRE(port > 0);
  REQUIRE(v.str("relay_line"));
  const std::string line = *v.str("relay_line");
  CHECK(line.find(":" + std::to_string(port) + "#") != std::string::npos);
  CHECK((line.rfind("mediaviewer://relay-tls#", 0) == 0) == look);
  CHECK(*v.str("relay_code") == (look ? line : serve::relay_connect_code(line)));
  CHECK(line.size() > line.rfind('#') + 16);
  {
    std::ifstream in(pc.data / "host" / "host.json", std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    CHECK(mv::json::parse(text.str(), 4)->boolean("vpn") == true);
    CHECK(text.str().find(line.substr(line.rfind('#') + 1)) == std::string::npos);  // the key is the host's secret
  }
  // Hidden: gone from what the card reads; asked for again, the same line.
  v = app.ask(R"({"do":"host_vpn_hide"})");
  CHECK_FALSE(v.str("relay_line"));
  v = app.ask(R"({"do":"host_vpn_line"})");
  REQUIRE(v.str("relay_line"));
  CHECK(*v.str("relay_line") == line);

  // A phone pairs from the card's code with the VPN on, and reads a photo.
  v = app.ask(R"({"do":"pair"})");
  REQUIRE(*v.str("error") == "");
  const auto code = mv::mobile::parse_pair_payload(*v.str("qr"));
  REQUIRE(code);
  CHECK(code->relay.empty());  // the host's relay is behind the same router: no route of use to a phone
  serve::client::options o;
  o.access_key = code->access_key;
  o.device_key = random_key();
  o.service_key = code->identity;
  o.id = "bbbbbbbbbbbbbbbb";
  o.name = "phone";
  o.pair_code = code->code;
  o.device_name = "iPhone";
  const auto service_port = static_cast<std::uint16_t>(v.find("host")->integer("service_port").value_or(0));
  auto l = sp::net::connect({"::1", service_port}, 3000);
  REQUIRE(l);
  auto phone = serve::client::open(std::shared_ptr<sp::link>(std::move(*l)), o);
  REQUIRE(phone);
  auto roots = (*phone)->roots();
  REQUIRE(roots);
  std::string photos;
  for (const auto& r : *roots) {
    if (r.label == "Photos") photos = r.id;
  }
  REQUIRE_FALSE(photos.empty());
  CHECK(read_whole(**phone, photos, "a.jpg") == "jpeg bytes");
  (*phone)->close();

  // Off: the relay forwards nothing and the line is dropped.
  v = app.ask(R"({"do":"host_vpn","on":false})");
  INFO(*v.str("error") << " / " << *v.str("host_said"));
  CHECK(*v.str("error") == "");
  CHECK(v.find("host")->boolean("vpn") == false);
  CHECK(v.find("host")->boolean("vpn_on") == false);
  CHECK_FALSE(v.str("relay_line"));
}

// The phone's route to this computer, measured (docs/DEVELOPMENT.md "Phone route bench"):
// the real host (the test build of the program) on loopback, a phone paired from
// the card's code, rounds alternated VPN off / on. One JSON line per measurement.
//   mv_import_tests "[.phone-host-bench]"
//     MV_HOST_BENCH_MB      the file's size (default 256)
//     MV_HOST_BENCH_ROUNDS  rounds of each (default 4)
//     MV_HOST_BENCH_RANGES  range reads a round (default 200, 256 KB at random offsets)
TEST_CASE("phone pairing: the phone's route to this computer, VPN off and on", "[.phone-host-bench]") {
  const auto env = [](const char* k, long fallback) {
    const char* v = std::getenv(k);
    return v && *v ? std::atol(v) : fallback;
  };
  const std::uint64_t size = static_cast<std::uint64_t>(env("MV_HOST_BENCH_MB", 256)) << 20;
  const long rounds = env("MV_HOST_BENCH_ROUNDS", 4), ranges = env("MV_HOST_BENCH_RANGES", 200);
  this_computer pc;
  {
    std::ofstream out(pc.photos / "big.mov", std::ios::binary);
    std::vector<char> block(1 << 20);
    randombytes_buf(block.data(), block.size());
    for (std::uint64_t at = 0; at < size; at += block.size()) out.write(block.data(), static_cast<std::streamsize>(block.size()));
  }
  desktop mac;
  host_link app(mac, pc);
  auto v = app.ask(setup_request(pc));
  REQUIRE(*v.str("error") == "");
  v = app.ask(R"({"do":"pair"})");
  const auto code = mv::mobile::parse_pair_payload(*v.str("qr"));
  REQUIRE(code);
  const auto port = static_cast<std::uint16_t>(v.find("host")->integer("service_port").value_or(0));
  serve::client::options o;
  o.access_key = code->access_key;
  o.device_key = random_key();
  o.service_key = code->identity;
  o.id = "bbbbbbbbbbbbbbbb";
  o.name = "phone";
  o.pair_code = code->code;
  o.device_name = "iPhone";
  const auto open = [&] {
    auto l = sp::net::connect({"::1", port}, 3000);
    REQUIRE(l);
    auto c = serve::client::open(std::shared_ptr<sp::link>(std::move(*l)), o);
    REQUIRE(c);
    o.pair_code.clear();  // redeemed once; paired from then on
    return std::move(*c);
  };
  std::string photos;
  {
    auto c = open();
    auto roots = c->roots();
    REQUIRE(roots);
    for (const auto& r : *roots) {
      UNSCOPED_INFO(r.label);
      if (r.label == "Photos") photos = r.id;
    }
  }
  REQUIRE_FALSE(photos.empty());
  using clock = std::chrono::steady_clock;
  const auto ms = [](clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
  // A read: ms to the first byte, ms in all, bytes.
  const auto read = [&](serve::client& c, std::uint64_t at, std::uint64_t len, std::uint32_t window, bool bulk) {
    const auto t0 = clock::now();
    auto st = c.read_range(photos, "big.mov", at, len, window, bulk);
    REQUIRE(st);
    double first = -1;
    std::uint64_t got = 0;
    for (;;) {
      auto n = (*st)->next(30000);
      REQUIRE(n);
      if (!*n) break;
      if (first < 0) first = ms(clock::now() - t0);
      got += (*n)->bytes.size();
    }
    return std::tuple{first, ms(clock::now() - t0), got};
  };
  std::mt19937_64 rng(1);
  for (long round = 0; round < rounds * 2; ++round) {
    const bool vpn = round % 2 == 1;
    v = app.ask(std::string(R"({"do":"host_vpn","on":)") + (vpn ? "true" : "false") + "}");
    REQUIRE(*v.str("error") == "");
    REQUIRE(v.find("host")->boolean("vpn_on") == vpn);
    auto c = open();  // a phone's session as it opens one: connect, handshake, admission
    for (const auto& [window, bulk, name] : {std::tuple{8u << 20, true, "whole_8mb_bulk"}, std::tuple{1u << 20, false, "whole_1mb"}}) {
      const auto [first, all, got] = read(*c, 0, UINT64_MAX, window, bulk);
      REQUIRE(got == size);
      std::printf("{\"round\":%ld,\"vpn\":%s,\"read\":\"%s\",\"first_ms\":%.2f,\"ms\":%.1f,\"mb_s\":%.1f}\n", round,
                  vpn ? "true" : "false", name, first, all, static_cast<double>(got) / (1 << 20) / (all / 1000));
    }
    std::vector<double> firsts, alls;
    for (long i = 0; i < ranges; ++i) {
      const std::uint64_t at = rng() % (size - (256u << 10));
      const auto [first, all, got] = read(*c, at, 256u << 10, 1u << 20, false);
      REQUIRE(got == (256u << 10));
      firsts.push_back(first);
      alls.push_back(all);
    }
    std::sort(firsts.begin(), firsts.end());
    std::sort(alls.begin(), alls.end());
    const auto q = [](const std::vector<double>& x, double p) { return x[static_cast<std::size_t>(p * (x.size() - 1))]; };
    std::printf("{\"round\":%ld,\"vpn\":%s,\"read\":\"range_256k\",\"first_p50_ms\":%.3f,\"first_p95_ms\":%.3f,"
                "\"p50_ms\":%.3f,\"p95_ms\":%.3f}\n",
                round, vpn ? "true" : "false", q(firsts, 0.5), q(firsts, 0.95), q(alls, 0.5), q(alls, 0.95));
    std::fflush(stdout);
    c->close();
  }
}

TEST_CASE("phone pairing: This computer with a DuckDNS name puts it in the code and the token in the host's store", "[phone-pairing][phone-self-host]") {
  this_computer pc;
  desktop mac;
  host_link app(mac, pc);
  const std::string token = "0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0";
  auto v = app.ask(setup_request(pc, "Home.duckdns.org", token));
  INFO(*v.str("error") << " / " << *v.str("host_said"));
  REQUIRE(*v.str("error") == "");
  const auto port = v.find("host")->integer("service_port").value_or(0);
  CHECK(*v.str("public") == "home.duckdns.org:" + std::to_string(port));
  CHECK(*v.find("host")->str("duckdns") == "home");
  // Where `host name duckdns` keeps them: host.json's "ddns", the token in the host's own store.
  std::ifstream in(pc.data / "host" / "host.json", std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  const auto settings = mv::json::parse(text.str(), 4);
  REQUIRE(settings);
  CHECK(*settings->str("ddns") == "home");
  CHECK(settings->integer("ddns_stamp").value_or(0) > 0);
  CHECK(text.str().find(token) == std::string::npos);  // never in a file anyone reads
  auto store = sp::secrets::file_store(utf8(pc.data / "host" / "secrets"));
  REQUIRE(store);
  const auto kept = store->get(mv::phone::self_host::kTokenSecret);
  REQUIRE(kept);
  CHECK(std::string(kept->begin(), kept->end()) == token);
  // Nothing the card shows holds it.
  CHECK(app.l->state_json().find(token) == std::string::npos);
}

TEST_CASE("phone pairing: This computer's DuckDNS name is changed after setup, and phones' outside address with it", "[phone-pairing][phone-self-host]") {
  this_computer pc;
  desktop mac;
  host_link app(mac, pc);
  auto v = app.ask(setup_request(pc));
  INFO(*v.str("error") << " / " << *v.str("host_said"));
  REQUIRE(*v.str("error") == "");
  REQUIRE(v.boolean("claimed") == true);
  CHECK(*v.find("host")->str("duckdns") == "");
  const std::string token = "0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0";

  // Checked before anything is kept.
  v = app.ask(R"({"do":"host_name","duckdns":"not a name!","duckdns_token":")" + token + "\"}");
  CHECK(*v.str("error") == "host_bad_name");
  v = app.ask(R"({"do":"host_name","duckdns":"home","duckdns_token":"nope"})");
  CHECK(*v.str("error") == "host_bad_token");
  CHECK(*v.find("host")->str("duckdns") == "");

  v = app.ask(R"({"do":"host_name","duckdns":"Home.duckdns.org","duckdns_token":")" + token + "\"}");
  CHECK(*v.str("error") == "");
  CHECK(*v.find("host")->str("duckdns") == "home");
  const auto port = v.find("host")->integer("service_port").value_or(0);
  REQUIRE(eventually([&] {
    auto t = mv::json::parse(app.l->state_json(), 6);
    return t && *t->str("public") == "home.duckdns.org:" + std::to_string(port);
  }, 40));
  CHECK(app.l->state_json().find(token) == std::string::npos);
}

TEST_CASE("phone pairing: This computer says what is wrong before anything runs", "[phone-pairing][phone-self-host]") {
  this_computer pc;
  desktop mac;
  host_link app(mac, pc);
  auto v = app.ask(R"({"do":"host_setup","folders":[]})");
  CHECK(*v.str("error") == "host_no_folders");
  v = app.ask(R"({"do":"host_setup","folders":[{"path":"/x","backup":true}]})");
  CHECK(*v.str("error") == "host_no_library");
  v = app.ask(setup_request(pc, "a.b", "0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0"));
  CHECK(*v.str("error") == "host_bad_name");
  v = app.ask(setup_request(pc, "home", "not-a-token"));
  CHECK(*v.str("error") == "host_bad_token");
  CHECK(pc.starts == 0);
  // The program's own refusal is shown in its words: a folder that is not there.
  mv::json::writer w;
  w.begin_object().key("do").string("host_setup").key("folders").begin_array();
  w.begin_object().key("path").string(utf8(pc.dir.root() / "gone")).end_object();
  w.end_array().end_object();
  v = app.ask(w.str());
  CHECK(*v.str("error") == "host_share");
  CHECK(v.str("host_said")->find("not a folder") != std::string::npos);
  CHECK(pc.starts == 0);
  CHECK_FALSE(v.boolean("claimed").value_or(false));
}

TEST_CASE("phone pairing: This computer with no driftwire says so", "[phone-pairing][phone-self-host]") {
  desktop mac;
  scratch_dir dir{"phone_no_driftwire"};
  mv::phone::link::options o;
  o.data_dir = utf8(dir.root() / "phone");
  o.key_store = [&dir]() { return sp::secrets::file_store(utf8(dir.root() / "keys")); };
  o.route = [&mac](const char* method, const std::string& json) { return desk::route_request(*mac.d, "phone", method, json); };
  o.self_host = [] { return mv::phone::self_host::where{}; };
  mv::phone::link l(std::move(o));
  REQUIRE(l.request(R"({"do":"host_setup","folders":[{"path":"/Volumes/P"}]})"));
  mv::json::value v;
  REQUIRE(eventually([&] {
    auto t = mv::json::parse(l.state_json(), 6);
    if (!t || !t->str("busy")->empty()) return false;
    v = *t;
    return true;
  }));
  CHECK(*v.str("error") == "no_driftwire_program");
  CHECK(v.find("host")->boolean("installed") == false);
}
#endif

TEST_CASE("phone pairing: the host's users are read freely, added only unlocked, removed without", "[phone-pairing][host-users]") {
  nas n;
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  auto s = m.session();
  REQUIRE(s);
  CHECK((*s)->caps().features.end() !=
        std::find((*s)->caps().features.begin(), (*s)->caps().features.end(), std::string(serve::kFeatureUsers)));
  auto list = (*s)->admin("{\"do\":\"users\"}");
  REQUIRE(list);
  CHECK(*list == "{\"users\":[]}");
  const std::string add = R"({"do":"user_set","name":"anna","role":"view","folders":["Photos"]})";
  std::string refusal;
  CHECK_FALSE((*s)->admin(add, nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  REQUIRE((*s)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  auto added = (*s)->admin(add);
  REQUIRE(added);
  CHECK(added->find("\"name\":\"anna\"") != std::string::npos);
  CHECK(added->find("\"applied\":0") != std::string::npos);
  CHECK(added->find("password") == std::string::npos);
  // Bad names and roles, and a password field, are refused or ignored: none is kept.
  CHECK_FALSE((*s)->admin(R"({"do":"user_set","name":"root","role":"view"})"));
  CHECK_FALSE((*s)->admin(R"({"do":"user_set","name":"ben","role":"boss"})"));
  REQUIRE((*s)->admin(R"({"do":"user_set","name":"ben","role":"change","password":"never kept"})"));
  {
    const auto bytes = n.store->get(mv::driftwire::serve::share_users::kUsersName);
    REQUIRE(bytes);
    CHECK(std::string(bytes->begin(), bytes->end()).find("never kept") == std::string::npos);
  }
  // Locked again: removing takes access away and needs nothing.
  REQUIRE((*s)->admin("{\"do\":\"lock\"}"));
  CHECK((*s)->admin(R"({"do":"user_remove","name":"ben"})"));
  CHECK_FALSE((*s)->admin(R"({"do":"user_remove","name":"ben"})"));  // gone already
  CHECK_FALSE((*s)->admin(R"({"do":"user_set","name":"anna","role":"admin"})", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");

  // The desktop's side: the same, through the desk's kept unlock.
  desktop mac;
  nas other;
  REQUIRE(mac.d->claim(utf8(other.share), other.local(), "", kPass, true));
  auto rows = mac.d->users("user_set", "cleo", "admin");
  REQUIRE(rows);
  CHECK(rows->find("\"cleo\"") != std::string::npos);
  REQUIRE(mac.d->lock());
  CHECK_FALSE(mac.d->users("user_set", "dan", "view"));
  CHECK(why_desk(*mac.d) == "needs-unlock");
  auto routed = desk::route_request(*mac.d, "phone", "users", "{}");
  REQUIRE(routed);
  CHECK(routed->find("cleo") != std::string::npos);
  CHECK(desk::route_request(*mac.d, "phone", "user_remove", R"({"name":"cleo"})"));
}

TEST_CASE("phone pairing: a device's role is in its caps; a desktop starts view-only; only change may write",
          "[phone-pairing][host-users]") {
  nas n;
  init_passphrase(n);
  claimer m(n);
  const auto pass = with_passphrase(kPass);
  REQUIRE(m.claim(&pass));
  auto owner_session = m.session();
  REQUIRE(owner_session);
  CHECK((*owner_session)->caps().role == "admin");
  REQUIRE((*owner_session)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  const fs::path folder = n.dir.root() / "role-backup";
  fs::create_directories(folder);
  mv::json::writer add;
  add.begin_object().key("do").string("add_root").key("label").string("Phone backup").key("path").string(utf8(folder));
  add.key("backup").begin_object().key("limit").integer(8000000).key("reserve").integer(0).end_object().end_object();
  auto added = (*owner_session)->admin(add.str());
  REQUIRE(added);
  const std::string root = *mv::json::parse(*added, 4)->str("id");
  const auto code_request = [](char c) {
    return "{\"do\":\"pair_code\",\"code\":\"" + std::string(32, c) + "\",\"ttl_ms\":60000}";
  };

  // A phone by a plain code: unlimited, "change", may write.
  REQUIRE((*owner_session)->admin(code_request('a')));
  const key32 phone = random_key();
  auto p = n.phone(phone, std::string(32, 'a'));
  REQUIRE(p);
  CHECK((*p)->caps().role == "change");
  CHECK(n.has_device(phone));

  // A desktop by a plain code: "view", on the grants (not the paired list), no guest, no write.
  REQUIRE((*owner_session)->admin(code_request('b')));
  const key32 desk_key = random_key();
  serve::client::options o;
  o.access_key = n.access;
  o.device_key = desk_key;
  o.service_key = n.identity;
  o.id = "cccccccccccccccc";
  o.pair_code = std::string(32, 'b');
  o.device_name = "Studio Mac";
  o.device_kind = serve::kDeviceDesktop;
  o.ops = serve::kAllOps | serve::kWriteOp;
  auto d = serve::client::open(n.connect(), o);
  REQUIRE(d);
  CHECK((*d)->caps().role == "view");
  CHECK_FALSE(n.has_device(desk_key));
  std::vector<serve::grants::grant> limited;
  REQUIRE(serve::grants::load(*n.store, limited));
  REQUIRE(limited.size() == 1);
  CHECK_FALSE(limited[0].backup);
  CHECK_FALSE(limited[0].guest);
  CHECK(limited[0].expires == 0);
  {
    auto w = writer(n, desk_key);
    CHECK(w->caps().role == "view");
    serve::client::write_refused why;
    CHECK_FALSE(backup_write(*w, root, "desk.jpg", why));
    CHECK(why.why == serve::kWhyNotAllowed);
  }
  const std::string desk_hex = mv::driftwire::key_hex(public_of(desk_key));
  // "change" adds access: refused locked, then given unlocked; the next session says so and writes.
  REQUIRE((*owner_session)->admin("{\"do\":\"lock\"}"));
  std::string refusal;
  CHECK_FALSE((*owner_session)->admin("{\"do\":\"grant\",\"key\":\"" + desk_hex + "\",\"role\":\"change\"}", nullptr, &refusal));
  CHECK(why_in(refusal) == "needs-unlock");
  CHECK_FALSE((*owner_session)->admin("{\"do\":\"grant\",\"key\":\"" + desk_hex + "\",\"role\":\"boss\"}"));
  CHECK_FALSE((*owner_session)->admin("{\"do\":\"grant\",\"key\":\"" + desk_hex + "\",\"role\":\"view\",\"backup\":true}"));
  REQUIRE((*owner_session)->unlock(pass.sign, nullptr, owner::kMinOps, owner::kMinMem));
  REQUIRE((*owner_session)->admin("{\"do\":\"grant\",\"key\":\"" + desk_hex + "\",\"role\":\"change\"}"));
  {
    auto w = writer(n, desk_key);
    CHECK(w->caps().role == "change");
    serve::client::write_refused why;
    CHECK(backup_write(*w, root, "desk.jpg", why));
  }
  // Back to "view": takes access away, no unlock needed.
  REQUIRE((*owner_session)->admin("{\"do\":\"lock\"}"));
  REQUIRE((*owner_session)->admin("{\"do\":\"grant\",\"key\":\"" + desk_hex + "\",\"role\":\"view\"}"));
  auto w = writer(n, desk_key);
  CHECK(w->caps().role == "view");
  // Wire form: kind only "desktop"; anything else is a phone.
  CHECK(serve::parse_pair(serve::pair_json(std::string(32, 'c'), "X", "desktop"))->kind == "desktop");
  CHECK(serve::parse_pair(R"({"code":")" + std::string(32, 'c') + R"(","kind":"fridge"})")->kind.empty());
}

// self-host-users-smb.md §12 (owner, 2026-11-27): each paired computer is a user of the host's
// share. Its pairing lists it for an account, the card renames it and sets its role, and once
// the host's step made its account the service hands the login to that computer alone, at home.
TEST_CASE("phone pairing: a paired computer is a user: renamed, its role set, its share login at home only",
          "[phone-pairing]") {
  namespace ds = mv::driftwire::serve::device_shares;
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  auto p = mac.d->start_pairing();
  REQUIRE(p);
  const key32 laptop = random_key();
  const auto open_as_computer = [&](const std::string& code) {
    serve::client::options o;
    o.access_key = n.access;
    o.device_key = laptop;
    o.service_key = n.identity;
    o.id = "cccccccccccccccc";
    o.name = "desktop";
    o.pair_code = code;
    o.device_name = "MacBook Pro";
    o.device_kind = serve::kDeviceDesktop;
    return serve::client::open(n.connect(), o);
  };
  {
    auto c = open_as_computer(p->code);
    REQUIRE(c);
    CHECK((*c)->caps().share_user.empty());  // no account made yet
  }
  const key32 pub = public_of(laptop);
  // Listed as a computer whose account waits for the host's step.
  auto list = mac.d->refresh_devices();
  REQUIRE(list);
  REQUIRE(list->size() == 1);
  CHECK((*list)[0].desktop);
  CHECK((*list)[0].share == "waiting");
  CHECK_FALSE((*list)[0].backup);  // a computer starts as "can view files"
  std::vector<ds::desk> desks;
  REQUIRE(ds::load(*n.store, desks));
  REQUIRE(desks.size() == 1);
  CHECK(desks[0].account == ds::account_for(pub));

  // Renamed on the card: the lists say the new name, and nothing else about it changed.
  REQUIRE(mac.d->rename(pub, "Tristan's MacBook"));
  list = mac.d->refresh_devices();
  REQUIRE(list);
  REQUIRE(list->size() == 1);
  CHECK((*list)[0].name == "Tristan's MacBook");
  CHECK_FALSE((*list)[0].backup);
  CHECK_FALSE(mac.d->rename(pub, "   "));
  CHECK_FALSE(mac.d->rename(random_key(), "Nobody"));

  // The host's step made the account as its pairing says (what `driftwire host users apply` saves).
  desks[0].password = "a-password-nobody-types-0123456789";
  desks[0].role = "view";
  desks[0].applied = 1;
  REQUIRE(ds::save(*n.store, desks));
  list = mac.d->refresh_devices();
  REQUIRE(list);
  CHECK((*list)[0].share == "ready");
  {
    auto c = open_as_computer({});
    REQUIRE(c);
    CHECK((*c)->caps().share_user == ds::account_for(pub));
    CHECK((*c)->caps().share_password == "a-password-nobody-types-0123456789");
  }
  // Away from home: never.
  n.own = false;
  {
    auto c = open_as_computer({});
    REQUIRE(c);
    CHECK((*c)->caps().share_user.empty());
  }
  n.own = true;

  // Its role changes on the card: its account waits for the step again, and until then no
  // login is handed out (the account still has the old rights).
  REQUIRE(mac.d->set_phone_backup(pub, true));
  list = mac.d->refresh_devices();
  REQUIRE(list);
  CHECK((*list)[0].backup);
  CHECK((*list)[0].share == "waiting");
  {
    auto c = open_as_computer({});
    REQUIRE(c);
    CHECK((*c)->caps().share_user.empty());
  }

  // Unpaired: its account is marked to go at the next step. It is on no list any more, so the
  // service counts it for the card until the step has taken it away.
  CHECK(mac.d->shares_leaving() == 0);
  REQUIRE(mac.d->revoke(pub));
  REQUIRE(ds::load(*n.store, desks));
  REQUIRE(desks.size() == 1);
  CHECK(desks[0].gone);
  list = mac.d->refresh_devices();
  REQUIRE(list);
  CHECK(list->empty());
  CHECK(mac.d->shares_leaving() == 1);
  desks.clear();  // as `driftwire host users apply` leaves it
  REQUIRE(ds::save(*n.store, desks));
  REQUIRE(mac.d->refresh_devices());
  CHECK(mac.d->shares_leaving() == 0);
}

// self-host-users-smb.md §13 (owner, 2026-11-28): "link a user to a device, then set that user's
// permission". A person's role reaches each of their devices, phone and computer alike; a device
// moved to nobody keeps what it had; unpaired, it belongs to no one.
TEST_CASE("phone pairing: a person's role is every device of theirs' role", "[phone-pairing]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  const auto pair = [&](const key32& k, bool computer, const std::string& name) {
    auto p = mac.d->start_pairing();
    REQUIRE(p);
    serve::client::options o;
    o.access_key = n.access;
    o.device_key = k;
    o.service_key = n.identity;
    o.id = "dddddddddddddddd";
    o.name = "device";
    o.pair_code = p->code;
    o.device_name = name;
    if (computer) o.device_kind = serve::kDeviceDesktop;
    REQUIRE(serve::client::open(n.connect(), o));
  };
  const key32 phone = random_key(), laptop = random_key();
  pair(phone, false, "iPhone");
  pair(laptop, true, "MacBook Pro");
  const auto row_of = [&](const key32& k) {
    auto list = mac.d->refresh_devices();
    REQUIRE(list);
    const auto it = std::find_if(list->begin(), list->end(), [&](const desk::device_row& r) { return r.key == public_of(k); });
    REQUIRE(it != list->end());
    return *it;
  };
  CHECK_FALSE(row_of(laptop).backup);  // a computer starts as "can view files"

  // Tristan can view files; both devices are his: both view.
  auto r = mac.d->people("person_set", R"({"name":"Tristan","role":"view"})");
  REQUIRE(r);
  for (const key32* k : {&phone, &laptop}) {
    REQUIRE(mac.d->people("device_person", "{\"key\":\"" + mv::driftwire::key_hex(public_of(*k)) + "\",\"person\":\"Tristan\"}"));
  }
  CHECK(row_of(phone).person == "Tristan");
  CHECK(row_of(laptop).person == "Tristan");
  CHECK_FALSE(row_of(phone).backup);
  CHECK_FALSE(row_of(laptop).backup);
  // One change on the person: both can change files, in the app and (the computer) on its share.
  REQUIRE(mac.d->people("person_set", R"({"name":"Tristan","role":"change"})"));
  CHECK(row_of(phone).backup);
  CHECK(row_of(laptop).backup);
  CHECK(row_of(laptop).share == "waiting");  // its account changes at the next step
  auto listed = mac.d->people("people", "{}");
  REQUIRE(listed);
  CHECK(listed->find("\"name\":\"Tristan\",\"role\":\"change\"") != std::string::npos);
  // A person who isn't there is refused; a device to nobody keeps its access.
  CHECK_FALSE(mac.d->people("device_person", "{\"key\":\"" + mv::driftwire::key_hex(public_of(phone)) + "\",\"person\":\"Anna\"}"));
  REQUIRE(mac.d->people("device_person", "{\"key\":\"" + mv::driftwire::key_hex(public_of(phone)) + "\",\"person\":\"\"}"));
  CHECK(row_of(phone).person.empty());
  CHECK(row_of(phone).backup);
  // Unpaired: it belongs to no one.
  REQUIRE(mac.d->revoke(public_of(laptop)));
  listed = mac.d->people("people", "{}");
  REQUIRE(listed);
  CHECK(listed->find("\"devices\":[]") != std::string::npos);
}

// Owner report 2026-12-14: a Mac paired the day before the service kept its computers (0.1.48)
// was refused Administer with no reason. The service now says why when a device asks for the
// admin op and is not given it, and the owner can mark such a device a computer from the host.
TEST_CASE("phone pairing: a computer listed as a phone is told why it may not administer, and can be marked one",
          "[phone-pairing][remote-admin]") {
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  const key32 laptop = random_key();
  // Paired as a phone: what a desktop paired before 0.1.48 is to the service (no "kind" kept).
  {
    auto p = mac.d->start_pairing();
    REQUIRE(p);
    serve::client::options o;
    o.access_key = n.access;
    o.device_key = laptop;
    o.service_key = n.identity;
    o.id = "dddddddddddddddd";
    o.name = "device";
    o.pair_code = p->code;
    o.device_name = "MacBook Pro";
    REQUIRE(serve::client::open(n.connect(), o));
  }
  const auto hello = [&](bool ask_admin) {
    serve::client::options o;
    o.access_key = n.access;
    o.device_key = laptop;
    o.service_key = n.identity;
    o.id = "dddddddddddddddd";
    o.name = "device";
    o.ops = serve::kAllOps | (ask_admin ? serve::kAdminOp : 0u);
    auto c = serve::client::open(n.connect(), o);
    REQUIRE(c);
    return (*c)->caps();
  };
  const auto row_of = [&](const key32& k) {
    auto list = mac.d->refresh_devices();
    REQUIRE(list);
    const auto it = std::find_if(list->begin(), list->end(), [&](const desk::device_row& r) { return r.key == public_of(k); });
    REQUIRE(it != list->end());
    return *it;
  };
  CHECK_FALSE(row_of(laptop).desktop);
  auto caps = hello(true);
  CHECK((caps.ops & serve::kAdminOp) == 0);
  CHECK(caps.admin_refused == "not-computer");
  CHECK(caps.role == "change");  // the owner's "can change files": not the reason
  // A client that does not ask (an older one, a phone) is told nothing new.
  CHECK(hello(false).admin_refused.empty());

  // The owner marks it a computer on the host: it keeps its access and is offered admin.
  REQUIRE(mac.d->set_computer(public_of(laptop)));
  CHECK(row_of(laptop).desktop);
  CHECK(row_of(laptop).backup);  // still "can change files"
  caps = hello(true);
  CHECK((caps.ops & serve::kAdminOp) != 0);
  CHECK(caps.admin_refused.empty());
  REQUIRE(mac.d->set_computer(public_of(laptop)));  // again: nothing changes
  // An unknown device is not found.
  CHECK_FALSE(mac.d->set_computer(public_of(random_key())));

  // A limit (an end date) takes the offer away again, and says so.
  REQUIRE(mac.d->grant(public_of(laptop), 3600));
  caps = hello(true);
  CHECK((caps.ops & serve::kAdminOp) == 0);
  CHECK(caps.admin_refused == "limited");
}

TEST_CASE("phone pairing: a computer whose time ran out waits for its account to be taken away", "[phone-pairing]") {
  namespace ds = mv::driftwire::serve::device_shares;
  namespace grants = mv::driftwire::serve::grants;
  nas n;
  desktop mac;
  REQUIRE(mac.d->claim(utf8(n.share), n.local(), ""));
  auto p = mac.d->start_pairing();
  REQUIRE(p);
  const key32 laptop = random_key();
  {
    serve::client::options o;
    o.access_key = n.access;
    o.device_key = laptop;
    o.service_key = n.identity;
    o.id = "cccccccccccccccc";
    o.name = "desktop";
    o.pair_code = p->code;
    o.device_name = "Guest's laptop";
    o.device_kind = serve::kDeviceDesktop;
    REQUIRE(serve::client::open(n.connect(), o));
  }
  // The step made its account; its access is timed.
  std::vector<ds::desk> desks;
  REQUIRE(ds::load(*n.store, desks));
  REQUIRE(desks.size() == 1);
  desks[0].password = "a-password-nobody-types-0123456789";
  desks[0].role = "view";
  desks[0].applied = 1;
  REQUIRE(ds::save(*n.store, desks));
  std::vector<grants::grant> limited;
  REQUIRE(grants::load(*n.store, limited));
  REQUIRE(limited.size() == 1);
  const std::int64_t t0 = 1'763'130'000;
  limited[0].expires = t0 + 3600;
  REQUIRE(grants::save(*n.store, limited));
  n.fake_now = t0;
  auto list = mac.d->refresh_devices();
  REQUIRE(list);
  REQUIRE(list->size() == 1);
  CHECK((*list)[0].share == "ready");

  // Ended: the account (and the password the computer holds) is still on the server until the
  // step takes it away, so the card's "Finish…" row shows.
  n.fake_now = t0 + 3601;
  list = mac.d->refresh_devices();
  REQUIRE(list);
  REQUIRE(list->size() == 1);
  CHECK((*list)[0].expired);
  CHECK((*list)[0].desktop);
  CHECK((*list)[0].share == "waiting");

  // Taken away (as `driftwire host users apply` leaves it): nothing waits until it is extended.
  desks[0].password.clear();
  desks[0].role.clear();
  desks[0].applied = 0;
  REQUIRE(ds::save(*n.store, desks));
  list = mac.d->refresh_devices();
  REQUIRE(list);
  CHECK((*list)[0].desktop);
  CHECK((*list)[0].share == "ended");
}
