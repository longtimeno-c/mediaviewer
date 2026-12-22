// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "mobile/link.h"

#include <sodium.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <optional>
#include <thread>

#include <sodium.h>

#include "core/json.h"
#include "wire/net.h"
#include "io/content_hash.h"
#include "io/file_port.h"
#include "wire/serve_wire.h"
#include "wire/splice.h"

namespace mv::mobile {

namespace dw = driftwire;
namespace serve = driftwire::serve;
using clock = std::chrono::steady_clock;

namespace {

constexpr int kConnectEachMs = 2500;  // a dead address, at most
constexpr int kStallMs = 15000;       // a read that has stopped moving
constexpr int kConvertStallMs = 60000;  // a converted segment's first bytes: behind the server's queue
// The relay starts service_config::relay_delay_ms (1.5 s) after the direct routes (Driftwire's
// own race delay), so a working direct path always wins and costs the relay nothing; once this
// session's link was relayed (direct SYNs dropped where the phone is now), relay_again_ms
// (300 ms), still long enough for a direct route that now works (home again) to win first.
constexpr int kRelayDelayMs = 1500;
// The public name starts service_config::public_delay_ms (400 ms) after the LAN address, or at once
// when every LAN attempt has failed: at home behind a router that loops its own public address back
// (hairpin NAT) both answer in the same few milliseconds, and a public winner sends every byte
// through the router's NAT, never moving back (owner's report 2026-12-14: 40 ms round trips and a
// slow share on the same network, against 4 ms to the server itself).
constexpr int kPublicDelayMs = 400;
// A LAN address that has answered (its TCP connect went through) is the server at home: the public
// name then waits for that attempt to end, not for the clock. Its handshake's few round trips can
// take longer than kPublicDelayMs on a slow or busy device, or over Wi-Fi in power save, and a
// public name that answers faster would then win the race at home after all. An answered attempt
// that fails lets the public name start at once; one that answered and then says nothing (another
// device at that address) holds it back at most this much longer.
constexpr int kAnsweredLanWaitMs = 2000;
// A read's window: what the service may send before the phone's credit comes back. A viewer or a
// seek keeps it small, so a seek's bytes are never far behind; a whole-file pull takes the most
// the service allows, since a window covers at most one round trip (1 MB is ~30 MB/s at 20 ms).
constexpr std::uint32_t kReadWindow = serve::kMaxStreamCredit / 8;
constexpr std::uint32_t kBulkReadWindow = serve::kMaxStreamCredit;

serve::client::options options_for(const service_config& c) {
  serve::client::options o;
  o.access_key = c.access_key;
  o.device_key = c.device_key;
  o.service_key = c.identity;
  o.id = c.device_id;
  o.name = c.device_name;
  // Backup (1.1) as well: a service from before it leaves `write` out of its caps.
  // Changing the shared folders (docs/design/28 "Changing files"): asked for always; a
  // service older than them, or a "view" device, leaves them out or refuses each request.
  o.ops = serve::kAllOps | serve::kWriteOp | serve::kWritesAtOnceOp | serve::kConvertOp | serve::kChangeOps |
          serve::kClaimsOp | serve::kAlbumsOp | serve::kThumbOp | serve::kRestoreOp;
  if (c.upgrade) o.ops |= serve::kUpgradeOp;  // granted only on a relayed link
  if (c.admin) o.ops |= serve::kAdminOp;  // granted to a device paired for good, behind the passphrase
  return o;
}

route_problem problem_of(serve::refusal why) {
  switch (why) {
    case serve::refusal::wrong_service: return route_problem::wrong_service;
    case serve::refusal::not_paired: return route_problem::not_paired;
    case serve::refusal::too_old: return route_problem::too_old;
    case serve::refusal::busy: return route_problem::busy;
    case serve::refusal::bad_code:
    case serve::refusal::too_many: return route_problem::bad_code;
    case serve::refusal::expired: return route_problem::expired;
    case serve::refusal::none: return route_problem::unreachable;
  }
  return route_problem::unreachable;
}

struct target {
  std::string text;
  std::string host;
  std::uint16_t port = 0;
  bool over_internet = false;
  bool relay = false;
  dw::relay::token token{};  // relay: this phone's waiter at it
};

// A link the race can cut while the relay's handshake owns it.
class shared_hop final : public dw::link {
 public:
  explicit shared_hop(std::shared_ptr<dw::link> inner) : inner_(std::move(inner)) {}
  expected write_all(std::span<const std::uint8_t> b) override { return inner_->write_all(b); }
  result<std::size_t> read_some(std::span<std::uint8_t> into, int timeout_ms) override {
    return inner_->read_some(into, timeout_ms);
  }
  void shutdown() noexcept override { inner_->shutdown(); }
  dw::transport via() const noexcept override { return inner_->via(); }

 private:
  std::shared_ptr<dw::link> inner_;
};

// `with_relay`: a paired phone's routes. Pairing never goes through the relay
// (the service keeps waiters only for devices it already knows).
std::vector<target> targets_of(const service_config& c, bool with_relay = true) {
  std::vector<target> out;
  const auto add = [&](const std::string& text, bool internet) {
    target t;
    t.text = text;
    t.over_internet = internet;
    if (!text.empty() && split_host_port(text, t.host, t.port)) out.push_back(std::move(t));
  };
  add(c.local, false);
  add(c.public_name, true);
  if (with_relay && !c.relay.empty() && !out.empty()) {
    target t;
    t.text = c.relay;
    t.over_internet = true;
    t.relay = true;
    if (split_host_port(c.relay, t.host, t.port)) {
      key32 device_pub{};
      crypto_scalarmult_base(device_pub.data(), c.device_key.data());
      const auto tok = serve::relay_token(c.access_key, device_pub);
      std::memcpy(t.token.data(), tok.data(), t.token.size());
      out.push_back(std::move(t));
    }
  }
  return out;
}

// One attempt on one route's addresses. A winner keeps its result in the race;
// everything else that is still in flight is cut.
template <typename T>
struct race_state {
  std::mutex m;
  std::condition_variable cv;
  std::optional<T> winner;
  std::string winner_address;
  bool winner_internet = false;
  bool winner_relayed = false;
  int running = 0;
  int local_left = 0;      // LAN attempts not yet ended (a public route waits on them a while)
  int local_answered = 0;  // of those, the ones whose address answered (a public route waits on them)
  bool over = false;
  std::vector<std::shared_ptr<dw::link>> links;
  std::shared_ptr<dw::link> winner_link;
  std::vector<route_failure> failures;
};

// Every route at once; the first attempt `work` says succeeded wins. `work`
// runs on its own detached thread and may outlive this call by a connect's
// timeout, so it owns everything it touches (a value and a shared_ptr).
template <typename T, typename Work>
result<T> race(const std::vector<target>& targets, int timeout_ms, const cancel_flag* cancel,
               std::vector<route_failure>& failures, route_report& report, Work work,
               int relay_delay_ms = kRelayDelayMs, int public_delay_ms = kPublicDelayMs) {
  auto st = std::make_shared<race_state<T>>();
  st->running = static_cast<int>(targets.size());
  const auto is_local = [](const target& t) { return !t.over_internet && !t.relay; };
  st->local_left = static_cast<int>(std::count_if(targets.begin(), targets.end(), is_local));
  // A public route waits for the LAN only when there is a LAN address to wait for.
  const int public_wait_ms = st->local_left > 0 ? std::max(0, public_delay_ms) : 0;
  const int answered_wait_ms = public_wait_ms > 0 ? kAnsweredLanWaitMs : 0;
  const auto started = clock::now();
  for (const target& t : targets) {
    std::thread([st, t, work, started, timeout_ms, relay_delay_ms, public_wait_ms, answered_wait_ms,
                 local = is_local(t)]() mutable {
      if (!local && !t.relay && public_wait_ms > 0) {
        // Second to the LAN address: only when it has not answered by now, or at once when
        // every LAN attempt has already failed.
        std::unique_lock lock(st->m);
        const auto first = started + std::chrono::milliseconds(public_wait_ms);
        st->cv.wait_until(lock, first, [&] { return st->over || st->winner || st->local_left <= 0; });
        // A LAN address that answered is home, however long its handshake takes on this device:
        // wait for that attempt to end (kAnsweredLanWaitMs at most).
        if (!st->over && !st->winner && st->local_left > 0 && st->local_answered > 0) {
          st->cv.wait_until(lock, first + std::chrono::milliseconds(answered_wait_ms),
                            [&] { return st->over || st->winner || st->local_answered <= 0; });
        }
        if (st->over || st->winner) {
          --st->running;
          st->cv.notify_all();
          return;
        }
      }
      if (t.relay) {
        // Last: only when the direct routes have not answered by now, or
        // at once when every one of them has already failed.
        std::unique_lock lock(st->m);
        st->cv.wait_until(lock, started + std::chrono::milliseconds(relay_delay_ms),
                          [&] { return st->over || st->winner || st->running <= 1; });
        if (st->over || st->winner) {
          --st->running;
          st->cv.notify_all();
          return;
        }
      }
      // By name, always, so a NAT64 network can translate it (§7.3). Local
      // addresses are numeric and resolve to themselves.
      const auto addresses = dw::net::resolve(t.host);
      {
        std::lock_guard lock(st->m);
        st->running += static_cast<int>(addresses.size()) - 1;  // this route is one attempt per address
        if (local) st->local_left += static_cast<int>(addresses.size()) - 1;
        if (addresses.empty()) {
          st->failures.push_back({t.text, route_problem::unreachable});
          st->cv.notify_all();
        }
      }
      for (const auto& a : addresses) {
        std::thread([st, t, a, work, started, timeout_ms, relay_delay_ms, local]() mutable {
          // Every way out of this attempt counts it off the LAN's, under st->m.
          bool answered = false;
          const auto ended_locked = [&] {
            if (local) --st->local_left;
            if (answered) --st->local_answered;
          };
          const auto finish = [&](std::optional<route_problem> problem) {
            std::lock_guard lock(st->m);
            if (problem && !st->over) st->failures.push_back({t.text, *problem});
            ended_locked();
            --st->running;
            st->cv.notify_all();
          };
          auto linked = dw::net::connect({.address = dw::net::address_text(a), .port = t.port}, kConnectEachMs);
          if (!linked) {
            finish(route_problem::unreachable);
            return;
          }
          std::shared_ptr<dw::link> l = std::move(*linked);
          {
            std::lock_guard lock(st->m);
            if (st->over) {
              l->shutdown();
              ended_locked();
              --st->running;
              return;
            }
            st->links.push_back(l);
            if (local) {
              answered = true;
              ++st->local_answered;
              st->cv.notify_all();
            }
          }
          if (t.relay) {
            // Joined to this phone's waiter; the handshake past it is end to end.
            const int left = timeout_ms + relay_delay_ms -
                             static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - started).count());
            auto joined = dw::relay::join(std::make_unique<shared_hop>(l), t.token, std::max(500, left), [st] {
              std::lock_guard lock(st->m);
              return st->over;
            });
            if (!joined) {
              finish(route_problem::unreachable);
              return;
            }
            // The joined link carries the TCP one inside it: it takes its place
            // in the list, so a winner's own socket is never cut as a loser.
            std::shared_ptr<dw::link> j = std::move(*joined);
            std::lock_guard lock(st->m);
            std::replace(st->links.begin(), st->links.end(), l, j);
            l = std::move(j);
            if (st->over) {
              l->shutdown();
              ended_locked();
              --st->running;
              st->cv.notify_all();
              return;
            }
          }
          serve::refusal why = serve::refusal::none;
          auto done = work(l, why);
          if (!done) {
            finish(problem_of(why));
            return;
          }
          std::lock_guard lock(st->m);
          if (!st->over && !st->winner) {
            st->winner.emplace(std::move(*done));
            st->winner_link = l;
            st->winner_address = t.text;
            st->winner_internet = t.over_internet;
            st->winner_relayed = t.relay;
          }
          ended_locked();
          --st->running;
          st->cv.notify_all();
        }).detach();
      }
    }).detach();
  }
  // The relay starts late: it gets the whole time after its start, not what is left of it.
  const bool relayed = std::any_of(targets.begin(), targets.end(), [](const target& t) { return t.relay; });
  const auto until =
      clock::now() + std::chrono::milliseconds(timeout_ms + (relayed ? relay_delay_ms : 0) + public_wait_ms + answered_wait_ms);
  std::unique_lock lock(st->m);
  while (!st->winner && st->running > 0 && clock::now() < until) {
    if (cancel && cancel->stopped()) break;
    st->cv.wait_for(lock, std::chrono::milliseconds(50));
  }
  st->over = true;
  for (auto& l : st->links) {
    if (l != st->winner_link) l->shutdown();
  }
  failures = st->failures;
  if (!st->winner) {
    lock.unlock();
    if (cancel && cancel->stopped()) return err(status::cancelled);
    return err(status::io);
  }
  T out = std::move(*st->winner);
  report.address = st->winner_address;
  report.over_internet = st->winner_internet;
  report.relayed = st->winner_relayed;
  return out;
}

status status_of(serve::end_code code) {
  switch (code) {
    case serve::end_code::ok: return status::ok;
    case serve::end_code::refused: return status::permission_denied;
    case serve::end_code::not_found: return status::not_found;
    case serve::end_code::unsupported: return status::unsupported_format;
    case serve::end_code::too_many: return status::busy;
    case serve::end_code::error:
    case serve::end_code::bad_request:
    default: return status::io;
  }
}

}  // namespace

expected pair_device(const service_config& c, std::string_view code, route_report& report, const cancel_flag* cancel,
                     int timeout_ms) {
  const auto targets = targets_of(c, false);
  if (targets.empty()) return err(status::invalid_arg);
  const auto opts = options_for(c);
  const std::string code_copy(code), name = c.device_name;
  // Paired by the winning route, in one connection, as the desktop's service expects.
  // A loser that reached the service with a spent code loses honestly.
  auto opts_with_code = opts;
  opts_with_code.pair_code = code_copy;
  opts_with_code.device_name = name;
  opts_with_code.device_kind = c.device_kind;
  auto done = race<std::shared_ptr<serve::client>>(
      targets, timeout_ms, cancel, report.failures, report,
      [opts_with_code](std::shared_ptr<dw::link> l, serve::refusal& why) -> result<std::shared_ptr<serve::client>> {
        auto opened = serve::client::open(std::move(l), opts_with_code, &why);
        if (!opened) return err(opened.error());
        return std::shared_ptr<serve::client>(std::move(*opened));
      },
      kRelayDelayMs, c.public_delay_ms);
  if (!done) {
    for (const auto& f : report.failures) {
      if (f.problem == route_problem::wrong_service || f.problem == route_problem::not_paired ||
          f.problem == route_problem::bad_code || f.problem == route_problem::expired) {
        return err(status::permission_denied);
      }
      if (f.problem == route_problem::too_old) return err(status::unsupported_format);
    }
    return err(done.error());
  }
  (*done)->close();
  return {};
}

// ---- link_session ------------------------------------------------------------------------------

link_session::link_session(service_config c) : config_(std::move(c)) {
  key32 pub;
  crypto_scalarmult_base(pub.data(), config_.device_key.data());
  device_folder_id_ = serve::device_folder_id(pub);
  sodium_memzero(pub.data(), pub.size());
}

link_session::~link_session() {
  stop_upgrades(false);
  disconnect();
  stop_upgrades(true);
  // Stopped here, not by whichever thread lets go of it last: a retired client's pinger may hold
  // it, and ~udp_hub on that thread would join a thread waiting on that client's own lock.
  stop_udp_hub();
}

expected link_session::connect(route_report& report, const cancel_flag* cancel, int timeout_ms) {
  std::lock_guard single(connect_m_);
  {
    std::lock_guard lock(m_);
    if (shut_) return err(status::cancelled);
    // A live link is kept: foregrounding never cuts a copy, a clip or a read.
    if (live_ && !live_->closed()) {
      report = last_report_;
      return {};
    }
  }
  return race_locked(report, cancel, timeout_ms);
}

expected link_session::reconnect(route_report& report, const cancel_flag* cancel, int timeout_ms) {
  std::lock_guard single(connect_m_);
  {
    std::lock_guard lock(m_);
    if (shut_) return err(status::cancelled);
  }
  return race_locked(report, cancel, timeout_ms);
}

expected link_session::race_locked(route_report& report, const cancel_flag* cancel, int timeout_ms) {
  const auto targets = targets_of(config_);
  if (targets.empty()) return err(status::invalid_arg);
  const auto opts = options_for(config_);
  bool was_relayed = false;
  {
    std::lock_guard lock(m_);
    was_relayed = last_report_.relayed;
  }
  auto c = race<std::shared_ptr<serve::client>>(
      targets, timeout_ms, cancel, report.failures, report,
      [opts](std::shared_ptr<dw::link> l, serve::refusal& why) -> result<std::shared_ptr<serve::client>> {
        auto opened = serve::client::open(std::move(l), opts, &why);
        if (!opened) return err(opened.error());
        return std::shared_ptr<serve::client>(std::move(*opened));
      },
      was_relayed ? config_.relay_again_ms : config_.relay_delay_ms, config_.public_delay_ms);
  if (!c) {
    for (const auto& f : report.failures) {
      if (f.problem == route_problem::wrong_service || f.problem == route_problem::not_paired ||
          f.problem == route_problem::expired) {
        return err(status::permission_denied);
      }
      if (f.problem == route_problem::too_old) return err(status::unsupported_format);
      if (f.problem == route_problem::busy) return err(status::busy);
    }
    return err(c.error());
  }
  std::shared_ptr<serve::client> previous;
  {
    std::lock_guard lock(m_);
    if (shut_) {
      (*c)->close();
      return err(status::cancelled);
    }
    // Swapped, never closed here: reads already running on the old client hold
    // it and finish on it; it closes when the last of them lets go.
    if (live_ && live_->closed()) udp_ending_locked();  // it died idle: dropped() never saw it
    previous = std::move(live_);
    if (previous) {
      std::erase_if(retired_, [](const auto& w) { return w.expired(); });
      retired_.push_back(previous);  // closed by shut_down if a read still holds it then
    }
    live_ = std::move(*c);
    last_report_ = report;
    // The service's word on where it is now: the next race, and the host's saved copy, use it.
    // Its key was pinned by this handshake, so these lead nowhere but here.
    const auto& caps = live_->caps();
    if (!caps.local.empty()) config_.local = caps.local;
    if (!caps.public_name.empty()) config_.public_name = caps.public_name;
    if (!caps.relay.empty()) config_.relay = caps.relay;
  }
  bool udp = false;
  {
    std::lock_guard lock(m_);
    udp = wants_udp_locked();
  }
  if ((report.relayed && config_.upgrade && (live_caps_ops() & serve::kUpgradeOp) != 0) || udp) start_upgrades();
  return {};
}

std::uint32_t link_session::live_caps_ops() const {
  std::lock_guard lock(m_);
  return live_ ? live_->caps().ops : 0;
}

// ---- a direct path after the relay (docs/plans/nas-relay.md §9) --------------------------------

void link_session::set_upgrade_policy(bool on_cellular, bool allowed_on_cellular) noexcept {
  std::lock_guard lock(up_m_);
  const bool before = upgrade_allowed();
  on_cellular_.store(on_cellular);
  cellular_ok_.store(allowed_on_cellular);
  // Only a change to allowed (onto Wi-Fi, or switched on) tries at once; the host
  // says this often, and anything else keeps the 1, 5, 15, 60 minute spacing.
  if (!before && upgrade_allowed()) {
    up_now_ = true;
    up_cv_.notify_all();
  }
}

bool link_session::upgrade_allowed() const noexcept { return !on_cellular_.load() || cellular_ok_.load(); }

void link_session::start_upgrades() {
  std::lock_guard lock(up_m_);
  up_now_ = true;
  if (up_stop_) return;
  if (up_running_) {
    up_cv_.notify_all();
    return;
  }
  // One that ended (moved, or the link was not relayed then): its thread has
  // returned, so this join does not wait; a new relayed link gets a new one.
  if (upgrader_.joinable()) upgrader_.join();
  try {
    up_running_ = true;
    upgrader_ = std::thread([this] { upgrade_loop(); });
  } catch (...) {
    up_running_ = false;  // no thread: the relay stays, as when a try fails
  }
}

void link_session::stop_upgrades(bool join) noexcept {
  std::thread t;
  {
    std::lock_guard lock(up_m_);
    up_stop_ = true;
    if (up_rz_) up_rz_->shutdown();  // the punch and the ask end now
    if (up_link_) up_link_->shutdown();  // and a handshake on a punched link
    if (join) t = std::move(upgrader_);
  }
  up_cv_.notify_all();
  if (t.joinable()) t.join();  // with the port shut and the links closed, a try ends at once
}

void link_session::upgrade_loop() {
  static constexpr int kAfterMinutes[] = {1, 5, 15, 60};
  std::size_t tried = 0;
  auto next = clock::now();  // at once
  std::unique_lock lock(up_m_);
  while (!up_stop_) {
    up_cv_.wait_until(lock, next, [&] { return up_stop_ || up_now_; });
    if (up_stop_) break;
    if (!up_now_ && clock::now() < next) continue;
    up_now_ = false;
    lock.unlock();
    bool relayed = false, udp = false;
    {
      std::lock_guard l(m_);
      relayed = live_ && !live_->closed() && last_report_.relayed && !shut_;
      udp = wants_udp_locked();
    }
    if (udp) {
      (void)try_udp();  // once for this client: TCP stays if it fails
      lock.lock();
      if (up_now_) continue;  // reconnected meanwhile: start_upgrades found this thread running
      break;
    }
    bool moved = false;
    if (relayed && upgrade_allowed()) moved = try_upgrade();
    lock.lock();
    if (moved || !relayed) break;  // direct now, or nothing to move (a new relayed link starts it again)
    next = clock::now() + std::chrono::minutes(kAfterMinutes[std::min(tried, std::size(kAfterMinutes) - 1)]);
    ++tried;
  }
  up_running_ = false;  // under up_m_; the thread returns now
}

bool link_session::try_upgrade() {
  std::shared_ptr<serve::client> c;
  std::string relay_text;
  {
    std::lock_guard lock(m_);
    if (!live_ || shut_ || !last_report_.relayed) return false;
    c = live_;
    relay_text = last_report_.address;
  }
  auto opened = dw::net::open_rendezvous(config_.loopback_only);
  if (!opened) return false;
  std::shared_ptr<dw::net::tcp_rendezvous> rz(std::move(*opened));
  {
    std::lock_guard lock(up_m_);
    if (up_stop_) return false;
    up_rz_ = rz;
  }
  struct closer {
    link_session& s;
    std::shared_ptr<dw::net::tcp_rendezvous>& r;
    ~closer() {
      r->shutdown();
      std::lock_guard lock(s.up_m_);
      s.up_rz_.reset();
    }
  } close_it{*this, rz};
  // This side's candidates at the port: its own network, and its public side as the relay sees it.
  std::vector<serve::candidate> mine;
  if (config_.loopback_only) {
    mine.push_back({"127.0.0.1", rz->port()});
  } else {
    for (const auto& a : dw::net::local_addresses()) {
      if (mine.size() >= serve::kMaxCandidates - 1) break;
      mine.push_back({dw::net::address_text(a), rz->port()});
    }
  }
  std::string host;
  std::uint16_t port = 0;
  if (split_host_port(relay_text, host, port)) {
    std::vector<dw::net::endpoint> relay;
    if (const auto a = dw::net::parse_address(host)) {
      relay.push_back({dw::net::address_text(*a), port});
    } else if (const auto found = dw::net::resolve(host); !found.empty()) {
      relay.push_back({dw::net::address_text(found.front()), port});
    }
    if (!relay.empty()) {
      if (auto l = rz->next(relay, 3000)) {
        if (auto seen = dw::relay::ask_seen(**l, 3000)) {
          const bool known = std::any_of(mine.begin(), mine.end(), [&](const serve::candidate& m) {
            return m.address == seen->address && m.port == seen->port;
          });
          if (!known && mine.size() < serve::kMaxCandidates) mine.push_back({seen->address, seen->port});
        }
        (*l)->shutdown();
      }
    }
  }
  // Asked inside the sealed session: the relay sees neither side's list.
  auto answer = c->admin(serve::candidates_json(mine, "upgrade"));
  if (!answer) return false;
  std::vector<dw::net::endpoint> peers;
  for (const auto& t : serve::parse_candidates(*answer)) peers.push_back({t.address, t.port});
  if (peers.empty()) return false;
  // Every connection the punch makes, in turn, until one completes the whole
  // handshake: where more than one path opens, the two sides may hold
  // different ones first. Only this phone can complete it on any of them.
  std::shared_ptr<serve::client> fresh;
  const auto until = clock::now() + std::chrono::milliseconds(serve::kPunchMs);
  for (int n = 0; n < 8 && !fresh; ++n) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - clock::now()).count();
    if (left <= 0) break;
    auto punched = rz->next(peers, static_cast<int>(left));
    if (!punched) break;
    std::shared_ptr<dw::link> l(std::move(*punched));
    {
      std::lock_guard lock(up_m_);
      if (up_stop_) return false;
      up_link_ = l;
    }
    serve::refusal why = serve::refusal::none;
    auto direct = serve::client::open(l, options_for(config_), &why);
    {
      std::lock_guard lock(up_m_);
      up_link_.reset();
    }
    if (direct) fresh = std::move(*direct);
  }
  if (!fresh) return false;
  std::lock_guard single(connect_m_);
  std::lock_guard lock(m_);
  if (shut_ || live_ != c) {
    fresh->close();  // reconnected meanwhile: that one stands
    return false;
  }
  // As a reconnect swaps: reads running on the relayed client finish there.
  std::erase_if(retired_, [](const auto& w) { return w.expired(); });
  retired_.push_back(live_);
  live_ = std::move(fresh);
  last_report_.relayed = false;
  last_report_.upgraded = true;
  last_report_.address = "direct";
  return true;
}

bool link_session::upgrade_now_for_test() {
  {
    std::lock_guard lock(m_);
    if (!live_ || !last_report_.relayed) return false;
  }
  return upgrade_allowed() && try_upgrade();
}

// ---- the same address over UDP (service_config::udp) ------------------------------------------

// A UDP client that drops within kUdpShortLived of moving: TCP for kUdpHold before UDP again.
constexpr auto kUdpShortLived = std::chrono::minutes(2);
constexpr auto kUdpHold = std::chrono::minutes(10);

bool link_session::wants_udp_locked() const {
  if (!config_.udp || shut_ || !live_ || live_->closed() || live_->caps().udp == 0) return false;
  if (last_report_.relayed || last_report_.upgraded || last_report_.udp) return false;
  if (udp_tried_.lock() == live_) return false;  // once for each TCP client
  return clock::now() >= udp_hold_until_;
}

bool link_session::try_udp() {
  std::shared_ptr<serve::client> c;
  std::string address;
  {
    std::lock_guard lock(m_);
    if (!wants_udp_locked()) return false;
    c = live_;
    udp_tried_ = live_;
    address = last_report_.address;
  }
  // Where the TCP session went, the same address and port over UDP: the service listens on its TCP
  // port's number (caps' "udp" says it does), and through a router the outside port is the one the
  // host's router keeper forwards for UDP too (host_ports' port_wanted::udp), whatever the inside one.
  std::string host;
  std::uint16_t udp_port = 0;
  if (!split_host_port(address, host, udp_port)) return false;
  std::vector<dw::net::endpoint> to;
  if (const auto literal = dw::net::parse_address(host)) {
    to.push_back({dw::net::address_text(*literal), udp_port});
  } else {
    for (const auto& a : dw::net::resolve(host)) {
      if (to.size() >= 2) break;
      to.push_back({dw::net::address_text(a), udp_port});
    }
  }
  if (to.empty()) return false;
  std::shared_ptr<dw::udp_hub> hub;
  {
    std::lock_guard lock(up_m_);
    if (up_stop_) return false;
    if (!udp_hub_) {
      auto opened = dw::udp_hub::open(0, config_.loopback_only);
      if (!opened) return false;
      udp_hub_ = std::move(*opened);
    }
    hub = udp_hub_;
  }
  std::shared_ptr<serve::client> fresh;
  for (const auto& e : to) {
    std::shared_ptr<dw::link> l(hub->stream(e, randombytes_random()));
    {
      std::lock_guard lock(up_m_);
      if (up_stop_) return false;
      up_link_ = l;
    }
    auto opened = serve::client::open(l, options_for(config_));
    {
      std::lock_guard lock(up_m_);
      up_link_.reset();
    }
    if (opened) {
      fresh = std::move(*opened);
      break;
    }
    l->shutdown();
  }
  if (!fresh) return false;
  std::lock_guard single(connect_m_);
  std::lock_guard lock(m_);
  if (shut_ || live_ != c) {
    fresh->close();  // reconnected meanwhile: that one stands
    return false;
  }
  // As a reconnect swaps: reads running on the TCP client finish there; new ones go over UDP.
  std::erase_if(retired_, [](const auto& w) { return w.expired(); });
  retired_.push_back(live_);
  live_ = std::move(fresh);
  last_report_.udp = true;
  udp_since_ = clock::now();
  return true;
}

void link_session::udp_ending_locked() {
  if (last_report_.udp && clock::now() - udp_since_ < kUdpShortLived) udp_hold_until_ = clock::now() + kUdpHold;
}

void link_session::stop_udp_hub() noexcept {
  std::shared_ptr<dw::udp_hub> hub;
  {
    std::lock_guard lock(up_m_);
    hub = std::move(udp_hub_);
  }
  if (hub) hub->stop();
}

bool link_session::udp_settled_for_test() {
  std::thread t;
  {
    std::lock_guard lock(up_m_);
    t = std::move(upgrader_);
  }
  if (t.joinable()) t.join();  // a direct link's thread returns after its one try
  std::lock_guard lock(m_);
  return last_report_.udp;
}

void link_session::shut_down() noexcept {
  stop_upgrades(false);
  std::vector<std::shared_ptr<serve::client>> still_reading;
  {
    std::lock_guard lock(m_);
    shut_ = true;
    for (auto& w : retired_) {
      if (auto c = w.lock()) still_reading.push_back(std::move(c));
    }
    retired_.clear();
  }
  for (auto& c : still_reading) c->close();
  disconnect();
  streams_cv_.notify_all();
  stop_upgrades(true);
  stop_udp_hub();
  std::vector<std::shared_ptr<link_session>> lanes;
  {
    std::lock_guard lock(m_);
    for (auto& w : lanes_) {
      if (auto l = w.lock()) lanes.push_back(std::move(l));
    }
    lanes_.clear();
  }
  for (auto& l : lanes) l->shut_down();
}

namespace {

// What open_lane hands out: the copy owns the lane, the session that opened it can still shut it.
class lane_handle final : public remote_file {
 public:
  explicit lane_handle(std::shared_ptr<link_session> s) : s_(std::move(s)) {}
  result<std::vector<serve::root_info>> roots() override { return s_->roots(); }
  result<std::vector<serve::list_entry>> list(const std::string& root, const std::string& rel) override {
    return s_->list(root, rel);
  }
  result<serve::stat_info> stat(const std::string& root, const std::string& rel) override { return s_->stat(root, rel); }
  expected read_range(const std::string& root, const std::string& rel, std::uint64_t at, std::uint64_t length,
                      const byte_sink& sink, const cancel_flag* cancel, bool bulk) override {
    return s_->read_range(root, rel, at, length, sink, cancel, bulk);
  }

 private:
  std::shared_ptr<link_session> s_;
};

}  // namespace

std::unique_ptr<remote_file> link_session::open_lane(const cancel_flag* cancel) {
  service_config c;
  {
    std::lock_guard lock(m_);
    // Relayed: the relay holds one waiter per phone, and a second sender would only wait for it.
    // Upgraded: the direct path was punched for this connection; the addresses may not answer.
    // UDP: one stream that keeps its speed through loss; more would only share the same line.
    if (shut_ || !live_ || live_->closed() || last_report_.relayed || last_report_.upgraded || last_report_.udp) {
      return nullptr;
    }
    c = config_;
  }
  c.relay.clear();
  c.udp = false;  // a lane is a second TCP session, the case UDP does not reach
  c.upgrade = false;
  auto lane = std::make_shared<link_session>(std::move(c));
  route_report report;
  if (!lane->connect(report, cancel)) return nullptr;
  {
    std::lock_guard lock(m_);
    if (!shut_) {
      std::erase_if(lanes_, [](const std::weak_ptr<link_session>& w) { return w.expired(); });
      lanes_.push_back(lane);
      return std::make_unique<lane_handle>(std::move(lane));
    }
  }
  lane->shut_down();  // Forget came while it connected
  return nullptr;
}

void link_session::disconnect() noexcept {
  std::shared_ptr<serve::client> gone;
  {
    std::lock_guard lock(m_);
    gone = std::move(live_);
    live_.reset();
  }
  if (gone) gone->close();
}

int link_session::grant(std::int64_t& expires_unix, bool& scoped) const {
  std::lock_guard lock(m_);
  if (!live_ || live_->closed()) return -1;
  if (!live_->caps().has_grant) return 0;
  expires_unix = live_->caps().grant_expires;
  scoped = live_->caps().grant_scoped;
  return 1;
}

int link_session::storage(std::string& word) const {
  std::lock_guard lock(m_);
  if (!live_ || live_->closed()) return -1;
  word = live_->caps().storage;
  return 1;
}

int link_session::lock_required() const {
  std::lock_guard lock(m_);
  if (!live_ || live_->closed()) return -1;
  return live_->caps().lock ? 1 : 0;
}

int link_session::lock_pin(std::string& verifier) const {
  std::lock_guard lock(m_);
  if (!live_ || live_->closed()) return -1;
  const auto& c = live_->caps();
  if (!c.lock || !c.lock_pin) return 0;
  verifier = driftwire::lock_pin::to_json(*c.lock_pin);
  return 1;
}

int link_session::role(std::string& word) const {
  std::lock_guard lock(m_);
  if (!live_ || live_->closed()) return -1;
  word = live_->caps().role;
  return 1;
}

int link_session::admin_word(std::string& word) const {
  std::lock_guard lock(m_);
  if (!live_ || live_->closed()) return -1;
  const auto& c = live_->caps();
  word = (c.ops & serve::kAdminOp) != 0 ? std::string("offered")
         : c.admin_refused.empty()      ? std::string("older")
                                        : c.admin_refused;
  return 1;
}

bool link_session::share_login(std::string& user, std::string& password) const {
  std::lock_guard lock(m_);
  if (!live_ || live_->closed() || live_->caps().share_user.empty()) return false;
  user = live_->caps().share_user;
  password = live_->caps().share_password;
  return true;
}

void link_session::addresses(std::string& local, std::string& public_name, std::string& relay) const {
  std::lock_guard lock(m_);
  local = config_.local;
  public_name = config_.public_name;
  relay = config_.relay;
}

bool link_session::connected() const {
  std::lock_guard lock(m_);
  return live_ && !live_->closed();
}

void link_session::dropped(const std::shared_ptr<serve::client>& c) noexcept {
  std::lock_guard lock(m_);
  if (live_ != c) return;
  // A UDP client lost soon after it began: a network that let the handshake through, then stopped
  // UDP. The next connects stay on TCP a while (one that ran long was lost as TCP would have been).
  udp_ending_locked();
  // Other reads may still be on it: Forget must be able to cut them, as for a swapped-out client.
  std::erase_if(retired_, [](const auto& w) { return w.expired(); });
  retired_.push_back(live_);
  live_.reset();
}

result<std::shared_ptr<serve::client>> link_session::client(const cancel_flag* cancel) {
  {
    std::lock_guard lock(m_);
    if (live_ && !live_->closed()) return live_;
  }
  route_report report;
  if (auto c = connect(report, cancel); !c) return err(c.error());  // single-flight: re-checks under connect_m_
  std::lock_guard lock(m_);
  if (live_) return live_;
  return err(status::io);
}

// One below the service's limit: it frees a slot only after the end of a stream has gone out.
constexpr std::size_t kClientStreams = serve::kMaxStreams - 1;

class link_session::stream_slot {
 public:
  stream_slot(link_session& s, const cancel_flag* cancel) : s_(s) {
    std::unique_lock lock(s_.streams_m_);
    while (s_.streams_ >= kClientStreams) {
      if ((cancel && cancel->stopped()) || s_.is_shut()) return;
      s_.streams_cv_.wait_for(lock, std::chrono::milliseconds(50));
    }
    ++s_.streams_;
    held_ = true;
  }
  ~stream_slot() {
    if (!held_) return;
    {
      std::lock_guard lock(s_.streams_m_);
      --s_.streams_;
    }
    s_.streams_cv_.notify_one();
  }
  [[nodiscard]] bool held() const noexcept { return held_; }
  stream_slot(const stream_slot&) = delete;
  stream_slot& operator=(const stream_slot&) = delete;

 private:
  link_session& s_;
  bool held_ = false;
};

bool link_session::is_shut() const {
  std::lock_guard lock(m_);
  return shut_;
}

result<std::vector<serve::root_info>> link_session::roots() {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->roots();
  if (!r && r.error() == status::io) dropped(*c);
  return r;
}

result<std::vector<serve::list_entry>> link_session::list(const std::string& root, const std::string& rel) {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->list(root, rel);
  if (!r && r.error() == status::io) dropped(*c);
  return r;
}

result<serve::stat_info> link_session::stat(const std::string& root, const std::string& rel) {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->stat(root, rel);
  if (!r && r.error() == status::io) dropped(*c);
  return r;
}

result<serve::client::albums_answer> link_session::albums(std::int64_t since, const std::string& put) {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->albums(since, put);
  if (!r && r.error() == status::io) dropped(*c);
  return r;
}

expected link_session::read_range(const std::string& root, const std::string& rel, std::uint64_t at,
                                  std::uint64_t length, const byte_sink& sink, const cancel_flag* cancel, bool bulk) {
  stream_slot slot(*this, cancel);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(cancel);
  if (!c) return err(c.error());
  if (cancel && cancel->stopped()) return err(status::cancelled);
  auto stream = (*c)->read_range(root, rel, at, length, bulk ? kBulkReadWindow : kReadWindow, bulk);
  if (!stream) {
    dropped(*c);
    return err(stream.error());
  }
  auto last_data = clock::now();
  for (;;) {
    if (cancel && cancel->stopped()) {
      (*stream)->cancel();
      return err(status::cancelled);
    }
    auto chunk = (*stream)->next(250);
    if (!chunk) {
      if (chunk.error() == status::timeout) {
        if (clock::now() - last_data > std::chrono::milliseconds(kStallMs)) {
          (*stream)->cancel();
          dropped(*c);
          return err(status::io);
        }
        continue;
      }
      dropped(*c);
      return err(status::io);
    }
    if (!*chunk) {
      const auto code = (*stream)->code();
      if (code == serve::end_code::ok) return {};
      return err(status_of(code));
    }
    last_data = clock::now();
    if (!sink((*chunk)->offset, (*chunk)->bytes)) {
      (*stream)->cancel();
      return err(status::cancelled);
    }
  }
}

result<bool> link_session::can_convert() {
  auto c = client(nullptr);
  if (!c) return err(c.error());
  return ((*c)->caps().ops & serve::kConvertOp) != 0;
}

result<serve::convert_plan> link_session::convert_plan(const std::string& root, const std::string& rel,
                                                       const cancel_flag* cancel) {
  stream_slot slot(*this, cancel);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(cancel);
  if (!c) return err(c.error());
  auto p = (*c)->convert_plan_of(root, rel);
  if (!p && p.error() == status::io) dropped(*c);
  return p;
}

expected link_session::convert_read(const std::string& root, const std::string& rel, std::uint32_t segment,
                                    const byte_sink& sink, const cancel_flag* cancel) {
  stream_slot slot(*this, cancel);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(cancel);
  if (!c) return err(c.error());
  if (cancel && cancel->stopped()) return err(status::cancelled);
  auto stream = (*c)->convert_segment(root, rel, segment, serve::kMaxStreamCredit / 8);
  if (!stream) {
    if (stream.error() != status::unsupported_format) dropped(*c);
    return err(stream.error());
  }
  auto last_data = clock::now();
  bool any = false;
  for (;;) {
    if (cancel && cancel->stopped()) {
      (*stream)->cancel();
      return err(status::cancelled);
    }
    auto chunk = (*stream)->next(250);
    if (!chunk) {
      if (chunk.error() == status::timeout) {
        if (clock::now() - last_data > std::chrono::milliseconds(any ? kStallMs : kConvertStallMs)) {
          (*stream)->cancel();
          return err(status::io);  // the server's encoder, not the link: the link stays
        }
        continue;
      }
      dropped(*c);
      return err(status::io);
    }
    if (!*chunk) {
      const auto code = (*stream)->code();
      if (code == serve::end_code::ok) return {};
      if (code == serve::end_code::unsupported) return err(status::unsupported_format);
      return err(status_of(code));
    }
    any = true;
    last_data = clock::now();
    if (!sink((*chunk)->offset, (*chunk)->bytes)) {
      (*stream)->cancel();
      return err(status::cancelled);
    }
  }
}

result<bool> link_session::can_thumb() {
  auto c = client(nullptr);
  if (!c) return err(c.error());
  return ((*c)->caps().ops & serve::kThumbOp) != 0;
}

result<std::vector<std::uint8_t>> link_session::thumb(const std::string& root, const std::string& rel,
                                                      std::uint32_t edge, const std::function<bool()>& stop) {
  const auto stopped = [&] { return stop && stop(); };
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  if (stopped()) return err(status::cancelled);
  auto stream = (*c)->thumb(root, rel, edge, static_cast<std::uint32_t>(serve::kMaxThumbBytes));
  if (!stream) {
    if (stream.error() != status::unsupported_format) dropped(*c);
    return err(stream.error());
  }
  std::vector<std::uint8_t> out;
  auto last_data = clock::now();
  bool any = false;
  for (;;) {
    if (stopped()) {
      (*stream)->cancel();
      return err(status::cancelled);
    }
    auto chunk = (*stream)->next(100);
    if (!chunk) {
      if (chunk.error() == status::timeout) {
        // The server's maker (a helper run), not the link: the link stays.
        if (clock::now() - last_data > std::chrono::milliseconds(any ? kStallMs : kConvertStallMs)) {
          (*stream)->cancel();
          return err(status::io);
        }
        continue;
      }
      dropped(*c);
      return err(status::io);
    }
    if (!*chunk) {
      const auto code = (*stream)->code();
      if (code == serve::end_code::ok) break;
      if (code == serve::end_code::unsupported) return err(status::unsupported_format);
      if (code == serve::end_code::too_many) return err(status::busy);
      return err(status_of(code));
    }
    any = true;
    last_data = clock::now();
    if ((*chunk)->offset != out.size() || out.size() + (*chunk)->bytes.size() > serve::kMaxThumbBytes) {
      (*stream)->cancel();
      return err(status::corrupt);
    }
    out.insert(out.end(), (*chunk)->bytes.begin(), (*chunk)->bytes.end());
  }
  if (out.size() < 4 || out[0] != 0xFF || out[1] != 0xD8) return err(status::corrupt);
  return out;
}

result<bool> link_session::can_write() {
  auto c = client(nullptr);
  if (!c) return err(c.error());
  return ((*c)->caps().ops & serve::kWriteOp) != 0;
}

result<bool> link_session::writes_at_once() {
  auto c = client(nullptr);
  if (!c) return err(c.error());
  return ((*c)->caps().ops & serve::kWritesAtOnceOp) != 0;
}

result<serve::client::write_done> link_session::write(const std::string& root, const std::string& rel, std::uint64_t size,
                                                      const std::string& hash_hex, std::uint64_t at,
                                                      const serve::client::read_fn& read,
                                                      const std::function<void(std::uint64_t)>& progress,
                                                      const cancel_flag* cancel, serve::client::write_refused* why,
                                                      bool meta, std::int64_t taken, const std::string& asset) {
  stream_slot slot(*this, cancel);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(cancel);
  if (!c) return err(c.error());
  const std::atomic<bool>* stop = cancel ? &cancel->stop : nullptr;
  auto r = (*c)->write(root, rel, size, hash_hex, at, read, progress, stop, why, meta, taken, asset);
  if (!r && (r.error() == status::io || r.error() == status::timeout)) dropped(*c);
  return r;
}

result<serve::claims_reply> link_session::claims(const std::string& root, const std::vector<serve::asset_ref>& asks,
                                                 const std::vector<serve::asset_ref>& drops) {
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->claims(root, asks, drops);
  // A slow answer is not a lost link (the service may be hashing): only a broken one is.
  if (!r && r.error() == status::io) dropped(*c);
  return r;
}

result<bool> link_session::changes_files() {
  auto c = client(nullptr);
  if (!c) return err(c.error());
  return (*c)->changes_files();
}

result<serve::client::change_done> link_session::add(const std::string& root, const std::string& rel,
                                                    std::uint64_t size, const std::string& hash_hex,
                                                    std::uint64_t at, const serve::client::read_fn& read,
                                                    const std::function<void(std::uint64_t)>& progress,
                                                    const cancel_flag* cancel, serve::client::change_refused* why,
                                                    std::int64_t taken, const std::string& asset) {
  stream_slot slot(*this, cancel);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(cancel);
  if (!c) return err(c.error());
  const std::atomic<bool>* stop = cancel ? &cancel->stop : nullptr;
  auto r = (*c)->add(root, rel, size, hash_hex, at, read, progress, stop, why, taken, asset);
  if (!r && (r.error() == status::io || r.error() == status::timeout)) dropped(*c);
  return r;
}

result<serve::client::change_done> link_session::add_file(const std::string& root, const std::string& rel,
                                                          const std::string& local_path,
                                                          const std::function<void(std::uint64_t, std::uint64_t)>& progress,
                                                          const cancel_flag* cancel, serve::client::change_refused* why,
                                                          std::int64_t taken, const std::string& asset) {
  // The phone's own file not there or unreadable is invalid_arg: never "not on the server", and
  // never a lost link (which would cut browsing and backup on the same link).
  io::file_reader in;
  if (auto o = in.open(local_path, io::read_mode::sequential); !o) return err(status::invalid_arg);
  const std::uint64_t size = in.size();
  // The hash the service checks what reached its disk against (BLAKE3, as serve::backup::hash_file),
  // read here so a stop ends a big file's hashing too.
  std::string hashed;
  {
    io::hasher h;
    std::vector<std::uint8_t> buf(1u << 20);
    for (std::uint64_t at = 0; at < size;) {
      if (cancel && cancel->stopped()) return err(status::cancelled);
      auto got = in.read_at(at, std::span<std::uint8_t>(buf.data(), static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), size - at))));
      if (!got || *got == 0) return err(status::invalid_arg);  // shorter than it said, or unreadable
      h.update(std::span<const std::uint8_t>(buf.data(), *got));
      at += *got;
    }
    hashed = h.finish().hex();
  }
  // A read of the phone's file that fails (or comes up short of its size) is remembered here: the
  // client reports it as io, which is not the link's fault.
  bool local_failed = false;
  const serve::client::read_fn read = [&in, &local_failed, size](std::uint64_t at,
                                                                  std::span<std::uint8_t> into) -> result<std::size_t> {
    auto got = in.read_at(at, into);
    if (!got || (*got == 0 && at < size)) {
      local_failed = true;
      return err(status::io);
    }
    return got;
  };
  serve::client::change_refused refused;
  std::uint64_t at = 0;
  bool reconnected = false;
  bool resent = false;
  int busy_waits = 0;
  result<serve::client::change_done> done = err(status::io);
  const std::atomic<bool>* stop = cancel ? &cancel->stop : nullptr;
  for (int attempt = 0; attempt < 12; ++attempt) {
    refused = {};
    // On the live client directly (not add()), so a local read error does not drop the link.
    stream_slot slot(*this, cancel);
    if (!slot.held()) return err(status::cancelled);
    auto c = client(cancel);
    if (!c) return err(c.error());
    done = (*c)->add(root, rel, size, hashed, at, read,
                     [&](std::uint64_t sent) {
                       if (progress) progress(sent, size);
                     },
                     stop, &refused, taken, asset);
    if (done) break;
    if (local_failed) return err(status::invalid_arg);
    if (refused.why == serve::client::change_why::offset) {
      at = refused.have;
      continue;
    }
    if (refused.why == serve::client::change_why::hash && !resent) {
      resent = true;  // once; a second is the server's disk, said as such
      at = 0;
      continue;
    }
    // "busy": the service still holds the stream a dropped link left on that name, until it
    // notices it is gone. Asked again after a short wait (a second or two in all).
    if (refused.why == serve::client::change_why::busy && reconnected && busy_waits < 6) {
      ++busy_waits;
      const auto until = clock::now() + std::chrono::milliseconds(100 * busy_waits);
      while (clock::now() < until) {
        if (cancel && cancel->stopped()) return err(status::cancelled);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      continue;
    }
    // The link dropped mid-file (or was closed under it, which ends the stream as cancelled though
    // nobody asked): once more on a new one, from where the service's copy ends. add() has already
    // A closed client is gone from live_ already.
    const bool stopped = cancel && cancel->stopped();
    const bool lost = done.error() == status::io || done.error() == status::timeout ||
                      (done.error() == status::cancelled && !stopped);
    if (done.error() == status::io || done.error() == status::timeout) dropped(*c);
    if (lost && !reconnected) {
      reconnected = true;
      continue;
    }
    break;
  }
  if (why) *why = refused;
  // A link that stayed lost is unreachable, never a cancel nobody asked for.
  if (!done && done.error() == status::cancelled && !(cancel && cancel->stopped())) return err(status::io);
  return done;
}

result<serve::client::change_done> link_session::make_folder(const std::string& root, const std::string& rel,
                                                            serve::client::change_refused* why) {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->make_folder(root, rel, why);
  if (!r && (r.error() == status::io || r.error() == status::timeout)) dropped(*c);
  return r;
}

result<serve::client::change_done> link_session::move(const std::string& root, const std::string& rel,
                                                     const std::string& to_root, const std::string& to_rel,
                                                     serve::client::change_refused* why) {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->move(root, rel, to_root, to_rel, why);
  if (!r && (r.error() == status::io || r.error() == status::timeout)) dropped(*c);
  return r;
}

result<serve::client::change_done> link_session::remove(const std::string& root, const std::string& rel,
                                                       serve::client::change_refused* why) {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->remove(root, rel, why);
  if (!r && (r.error() == status::io || r.error() == status::timeout)) dropped(*c);
  return r;
}

result<serve::client::change_done> link_session::restore(const std::string& root, const std::string& trash_rel,
                                                        const std::string& to_rel,
                                                        serve::client::change_refused* why) {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->restore(root, trash_rel, to_rel, why);
  if (!r && (r.error() == status::io || r.error() == status::timeout)) dropped(*c);
  return r;
}

result<std::vector<serve::list_entry>> link_session::list_whole(const std::string& root, const std::string& rel) {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  bool truncated = false;
  serve::end_code code = serve::end_code::ok;
  auto r = (*c)->list(root, rel, &code, false, &truncated);
  if (!r && r.error() == status::io) dropped(*c);
  if (!r && r.error() == status::permission_denied && code != serve::end_code::refused) return err(status::busy);
  if (r && truncated) return err(status::io);
  return r;
}

result<std::vector<serve::list_entry>> link_session::list_meta(const std::string& root, const std::string& rel) {
  stream_slot slot(*this, nullptr);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(nullptr);
  if (!c) return err(c.error());
  auto r = (*c)->list(root, rel, nullptr, true);
  if (!r && r.error() == status::io) dropped(*c);
  return r;
}

expected link_session::read_meta(const std::string& root, const std::string& rel, const byte_sink& sink,
                                 const cancel_flag* cancel) {
  stream_slot slot(*this, cancel);
  if (!slot.held()) return err(status::cancelled);
  auto c = client(cancel);
  if (!c) return err(c.error());
  auto stream = (*c)->read_range(root, rel, 0, UINT64_MAX, kBulkReadWindow, true, true);
  if (!stream) {
    dropped(*c);
    return err(stream.error());
  }
  for (;;) {
    if (cancel && cancel->stopped()) {
      (*stream)->cancel();
      return err(status::cancelled);
    }
    auto chunk = (*stream)->next(kStallMs);
    if (!chunk) {
      dropped(*c);
      return err(status::io);
    }
    if (!*chunk) {
      const auto code = (*stream)->code();
      if (code == serve::end_code::ok) return {};
      return err(status_of(code));
    }
    if (!sink((*chunk)->offset, (*chunk)->bytes)) {
      (*stream)->cancel();
      return err(status::cancelled);
    }
  }
}

// ---- administering the server (docs/plans/remote-admin.md) ----------------------------------------

struct link_session::kept_key {
  serve::owner::signer signer;
  serve::owner::salt_t salt{};
  std::uint64_t ops = 0, mem = 0;
  std::chrono::steady_clock::time_point until;
};

serve::client::derive_fn link_session::kept_derive() {
  std::shared_ptr<kept_key> k;
  {
    std::lock_guard lock(key_m_);
    k = key_;
  }
  return [k](const serve::owner::salt_t& salt, std::uint64_t ops, std::uint64_t mem) -> std::optional<serve::owner::signer> {
    if (!k || std::chrono::steady_clock::now() >= k->until || salt != k->salt || ops != k->ops || mem != k->mem) {
      return std::nullopt;
    }
    return k->signer;
  };
}

result<bool> link_session::admin_offered() {
  auto c = client(nullptr);
  if (!c) return err(c.error());
  return ((*c)->caps().ops & serve::kAdminOp) != 0;
}

namespace {
std::string why_of(const std::string& refusal) {
  const auto d = json::parse(refusal, 2);
  const std::string* w = d ? d->str("why") : nullptr;
  return w ? *w : std::string();
}
}  // namespace

result<std::string> link_session::unlock(const std::string& passphrase, std::string* refusal) {
  std::shared_ptr<kept_key> made;
  const auto derive = [&](const serve::owner::salt_t& salt, std::uint64_t ops, std::uint64_t mem)
      -> std::optional<serve::owner::signer> {
    if (made && made->salt == salt && made->ops == ops && made->mem == mem) return made->signer;  // the retry
    auto s = serve::owner::derive(passphrase, salt, ops, mem);
    if (s) {
      made = std::make_shared<kept_key>();
      made->signer = *s;
      made->salt = salt;
      made->ops = ops;
      made->mem = mem;
    }
    return s;
  };
  std::string why;
  result<std::string> r = err(status::internal);
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto c = client(nullptr);
    if (!c) return err(c.error());
    why.clear();
    r = (*c)->unlock(derive, &why);
    if (!r && (r.error() == status::io || r.error() == status::timeout)) dropped(*c);
    // The service answers at most one passphrase a second (a typo, then the right one at
    // once): wait that out and answer again with the key already made, rather than refuse.
    if (r || why_of(why) != "slow-down") break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  }
  if (refusal) *refusal = why;
  std::lock_guard lock(key_m_);
  key_ = r ? made : nullptr;
  if (key_) key_->until = std::chrono::steady_clock::now() + std::chrono::seconds(serve::owner::kUnlockSeconds);
  return r;
}

result<std::string> link_session::admin(const std::string& request_json, std::string* refusal) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto c = client(nullptr);
    if (!c) return err(c.error());
    std::string why;
    auto r = (*c)->admin(request_json, nullptr, &why);
    if (!r && why_of(why) == "needs-unlock") {
      // A new session after a drop, or the ten minutes on the service's clock: the kept key again.
      bool have = false;
      {
        std::lock_guard lock(key_m_);
        have = key_ && std::chrono::steady_clock::now() < key_->until;
      }
      std::string unlock_why;
      if (have && (*c)->unlock(kept_derive(), &unlock_why)) {
        why.clear();
        r = (*c)->admin(request_json, nullptr, &why);
      } else if (have) {
        const std::string reason = why_of(unlock_why);
        if (reason == "passphrase" || reason == "passphrase-changed") {
          std::lock_guard lock(key_m_);
          key_.reset();
        }
      }
    }
    if (refusal) *refusal = why;
    if (r || (r.error() != status::io && r.error() != status::timeout)) return r;
    dropped(*c);  // a dropped link: once more on a new one
  }
  return err(status::io);
}

void link_session::lock() {
  {
    std::lock_guard lock(key_m_);
    key_.reset();
  }
  if (auto c = client(nullptr)) (void)(*c)->admin("{\"do\":\"lock\"}");
}

}  // namespace mv::mobile

