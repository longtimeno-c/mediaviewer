// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "wire/serve_client.h"

#include <algorithm>

#include <sodium.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <thread>

#include "wire/keys.h"
#include "core/json.h"

namespace mv::driftwire::serve {

namespace {

constexpr int kAnswerMs = 8000;     // the caps
constexpr int kRequestMs = 15000;   // a list, stat or roots
constexpr int kClaimsMs = 60000;    // claims: the service may hash files to answer

// How far a read may be consumed before more credit goes out: half a window.
constexpr std::uint32_t kCreditRefill = 2;

}  // namespace

struct client::state {
  std::unique_ptr<channel> ch;
  caps_msg caps;
  std::array<std::uint8_t, 32> device_public{};  // what the service sees as peer_key
  std::atomic<std::uint32_t> next_id{1};

  // Per-stream, kept while its id can still come back.
  struct stream_slot {
    std::mutex m;
    std::condition_variable cv;
    std::deque<read_stream::chunk> queue;
    std::string collected;  // list: what the data frames added up to
    bool collecting = false;
    std::optional<end_code> ended;
    std::string end_json;
    bool cancelled = false;
    std::uint32_t consumed = 0;  // since credit last went out
    std::uint32_t window = 0;
    std::uint64_t queued = 0;    // bytes in `queue`
    std::uint64_t send_credit = 0;  // a write: bytes the service will take now
  };

  std::mutex m;
  std::map<std::uint32_t, std::shared_ptr<stream_slot>> slots;  // under m
  std::thread reader;
  std::atomic<bool> closing{false};
  mutable std::mutex why_m;
  std::string ended_why;  // under why_m

  void reader_loop();
  std::shared_ptr<stream_slot> open_slot(open_request& r);
  void remove(std::uint32_t id);
};

void client::state::remove(std::uint32_t id) {
  std::lock_guard lock(m);
  slots.erase(id);
}

std::shared_ptr<client::state::stream_slot> client::state::open_slot(open_request& r) {
  auto slot = std::make_shared<stream_slot>();
  r.id = next_id.fetch_add(1);
  std::lock_guard lock(m);
  slots[r.id] = slot;
  return slot;
}

void client::state::reader_loop() {
  message in;
  for (;;) {
    if (auto r = ch->receive(in); !r) break;
    if (in.type == msg::cancel) {
      const auto doc = json::parse(in.text(), 4);
      const std::string* why = doc ? doc->str("why") : nullptr;
      std::lock_guard lock(why_m);
      ended_why = why ? *why : "cancelled";
      break;
    }
    if (in.type == msg::stream_data) {
      const auto d = parse_data(in.body);
      if (!d) break;
      std::shared_ptr<stream_slot> slot;
      {
        std::lock_guard lock(this->m);
        const auto it = slots.find(d->id);
        if (it != slots.end()) slot = it->second;
      }
      if (!slot) continue;  // a stream cancelled here: what was on the wire
      bool over = false;
      {
        std::lock_guard lock(slot->m);
        if (slot->collecting) {
          slot->collected.append(reinterpret_cast<const char*>(d->bytes.data()), d->bytes.size());
          over = slot->collected.size() > kMaxListBytes + kBulkChunk;
        } else {
          slot->queue.push_back({d->offset, {d->bytes.begin(), d->bytes.end()}});
          slot->queued += d->bytes.size();
          over = slot->queued > std::uint64_t{slot->window} + kBulkChunk;  // past the credit it was given
        }
        slot->cv.notify_all();
      }
      if (over) {
        ch->shutdown();
        break;
      }
    } else if (in.type == msg::stream_credit) {
      // A write's credit, from the service.
      const auto c = parse_credit(in.body);
      if (!c) break;
      std::shared_ptr<stream_slot> slot;
      {
        std::lock_guard lock(this->m);
        const auto it = slots.find(c->id);
        if (it != slots.end()) slot = it->second;
      }
      if (!slot) continue;
      std::lock_guard lock(slot->m);
      slot->send_credit += c->bytes;
      slot->cv.notify_all();
    } else if (in.type == msg::stream_end) {
      const auto e = parse_end(in.body);
      if (!e) break;
      std::shared_ptr<stream_slot> slot;
      {
        std::lock_guard lock(this->m);
        const auto it = slots.find(e->id);
        if (it != slots.end()) slot = it->second;
      }
      if (!slot) continue;
      std::lock_guard lock(slot->m);
      slot->ended = e->code;
      slot->end_json = std::string(e->json);
      slot->cv.notify_all();
    }
  }
  // The session is over: every wait ends. Never a slot's lock under m: a
  // reader of a slot takes m while it is done with the slot.
  std::vector<std::shared_ptr<stream_slot>> waiting;
  {
    std::lock_guard lock(this->m);
    closing.store(true);
    for (auto& [id, slot] : slots) waiting.push_back(slot);
  }
  for (auto& slot : waiting) {
    std::lock_guard l(slot->m);
    slot->cv.notify_all();
  }
}

result<std::unique_ptr<client>> client::open(std::shared_ptr<link> l, const options& o, refusal* why) {
  if (why) *why = refusal::none;
  channel::options opts;
  opts.access_key = o.access_key;
  opts.static_key = o.device_key;
  auto ch = channel::open_library(l, o.id, o.name, opts);
  if (!ch) return err(ch.error());
  if (o.service_key && (*ch)->peer_key() != o.service_key) {
    if (why) *why = refusal::wrong_service;
    (*ch)->shutdown();
    return err(status::permission_denied);
  }
  const auto refused = [&why](const message& m) {
    const auto doc = json::parse(m.text(), 4);
    const std::string* text = doc ? doc->str("why") : nullptr;
    if (why && text) {
      *why = *text == "busy"       ? refusal::busy
             : *text == "bad-code" ? refusal::bad_code
             : *text == "too-many" ? refusal::too_many
             : *text == "expired"  ? refusal::expired
                                   : refusal::not_paired;
    }
  };
  message m;
  if (!o.pair_code.empty()) {
    (void)(*ch)->send(msg::serve_pair, pair_json(o.pair_code, o.device_name, o.device_kind));
    if (auto r = (*ch)->receive(m, kAnswerMs); !r) return err(r.error());
    if (m.type == msg::cancel) {
      refused(m);
      return err(status::permission_denied);
    }
    if (m.type != msg::serve_paired) return err(status::corrupt);
  }
  // Not checked here: a service that refused this device has said so and may
  // already be closing, and the refusal is what the receive below reads.
  (void)(*ch)->send(msg::serve_hello, hello_json(o.ops));
  if (auto r = (*ch)->receive(m, kAnswerMs); !r) return err(r.error());
  if (m.type == msg::cancel) {
    refused(m);
    return err(status::permission_denied);
  }
  if (m.type != msg::serve_caps) return err(status::corrupt);
  const auto caps = parse_caps(m.text());
  if (!caps) return err(status::corrupt);
  if ((caps->ops & o.ops) == 0) {
    if (why) *why = refusal::too_old;
    (*ch)->shutdown();
    return err(status::unsupported_format);
  }
  std::unique_ptr<client> c(new client());
  c->st_ = std::make_shared<state>();
  c->st_->ch = std::move(*ch);
  c->st_->caps = *caps;
  crypto_scalarmult_base(c->st_->device_public.data(), o.device_key.data());
  state* st = c->st_.get();
  st->reader = std::thread([st] { st->reader_loop(); });
  return c;
}

client::~client() {
  close();
  if (st_ && st_->reader.joinable()) st_->reader.join();
}

const caps_msg& client::caps() const noexcept { return st_->caps; }

void client::close() noexcept {
  if (!st_) return;
  st_->closing.store(true);
  if (st_->ch) (void)st_->ch->cancel(kCancelWaitMs);
}

bool client::closed() const noexcept { return st_->closing.load() || st_->ch->closed(); }

std::string client::ended_why() const {
  std::lock_guard lock(st_->why_m);
  return st_->ended_why;
}

// ---- reads -----------------------------------------------------------------------------------

struct client::read_stream::state {
  std::shared_ptr<client::state> c;
  std::shared_ptr<client::state::stream_slot> slot;
  std::uint32_t id = 0;
};

client::read_stream::~read_stream() {
  if (st_) cancel();
}

end_code client::read_stream::code() const {
  std::lock_guard lock(st_->slot->m);
  return st_->slot->ended.value_or(end_code::ok);
}

void client::read_stream::cancel() {
  if (!st_) return;
  bool over = false;
  {
    std::lock_guard lock(st_->slot->m);
    over = st_->slot->cancelled || st_->slot->ended.has_value();
    st_->slot->cancelled = true;
  }
  if (over) {
    st_->c->remove(st_->id);
    return;
  }
  (void)st_->c->ch->send(msg::stream_cancel, encode_cancel(st_->id));
  st_->c->remove(st_->id);
}

result<std::optional<client::read_stream::chunk>> client::read_stream::next(int timeout_ms) {
  auto& slot = *st_->slot;
  std::unique_lock lock(slot.m);
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (slot.queue.empty() && !slot.ended) {
    if (st_->c->closing.load() || st_->c->ch->closed()) return err(status::io);
    if (slot.cv.wait_until(lock, std::min(until, std::chrono::steady_clock::now() + std::chrono::milliseconds(200))) ==
            std::cv_status::timeout &&
        std::chrono::steady_clock::now() >= until && slot.queue.empty() && !slot.ended) {
      return err(status::timeout);
    }
  }
  if (slot.queue.empty()) {
    lock.unlock();  // remove() takes the client's lock, which is taken before a slot's
    st_->c->remove(st_->id);
    return std::optional<chunk>{};
  }
  chunk out = std::move(slot.queue.front());
  slot.queue.pop_front();
  slot.queued -= out.bytes.size();
  slot.consumed += static_cast<std::uint32_t>(out.bytes.size());
  std::uint32_t refill = 0;
  if (slot.consumed >= slot.window / kCreditRefill) {
    refill = slot.consumed;
    slot.consumed = 0;
  }
  const bool done = slot.ended.has_value();
  lock.unlock();
  if (refill != 0 && !done) (void)st_->c->ch->send(msg::stream_credit, encode_credit(st_->id, refill));
  return std::optional<chunk>(std::move(out));
}

result<std::unique_ptr<client::read_stream>> client::read_range(const std::string& root, const std::string& rel,
                                                                std::uint64_t at, std::uint64_t length,
                                                                std::uint32_t window, bool bulk, bool meta) {
  if (meta && (st_->caps.ops & kWriteOp) == 0) return err(status::unsupported_format);  // an older service would read root/<rel>
  open_request r;
  r.kind = op::read_range;
  r.meta = meta;
  r.root = root;
  r.rel = rel;
  r.at = at;
  r.length = length;
  r.credit = std::min(window, kMaxStreamCredit);
  r.bulk = bulk;
  auto slot = st_->open_slot(r);
  slot->window = r.credit;
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  std::unique_ptr<read_stream> rs(new read_stream());
  rs->st_ = std::make_shared<read_stream::state>();
  rs->st_->c = st_;
  rs->st_->slot = std::move(slot);
  rs->st_->id = r.id;
  return rs;
}

// ---- the one-shot operations ----------------------------------------------------------------

namespace {

// Waits for `slot`'s end, a window's worth of bytes at a time if it streams.
template <typename StatePtr, typename SlotPtr>
result<end_code> finish(const StatePtr& st, const SlotPtr& slot, std::uint32_t id, end_code* out) {
  // A deadline for silence, not for a listing that is still arriving.
  auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRequestMs);
  std::unique_lock lock(slot->m);
  while (!slot->ended) {
    if (st->closing.load() || st->ch->closed()) return err(status::io);
    // Everything a list has streamed so far is consumed: more credit.
    if (slot->collecting && slot->collected.size() > slot->consumed) {
      const auto n = static_cast<std::uint32_t>(slot->collected.size() - slot->consumed);
      slot->consumed = static_cast<std::uint32_t>(slot->collected.size());
      until = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRequestMs);
      lock.unlock();
      (void)st->ch->send(msg::stream_credit, encode_credit(id, n));
      lock.lock();
      continue;
    }
    if (slot->cv.wait_for(lock, std::chrono::milliseconds(200)) == std::cv_status::timeout &&
        std::chrono::steady_clock::now() >= until) {
      lock.unlock();
      (void)st->ch->send(msg::stream_cancel, encode_cancel(id));  // the service stops holding it
      return err(status::timeout);
    }
  }
  if (out) *out = *slot->ended;
  return *slot->ended;
}

}  // namespace

result<std::vector<root_info>> client::roots(end_code* code) {
  open_request r;
  r.kind = op::roots;
  auto slot = st_->open_slot(r);
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  auto done = finish(st_, slot, r.id, code);
  st_->remove(r.id);
  if (!done) return err(done.error());
  if (*done != end_code::ok) return err(status::permission_denied);
  auto parsed = parse_roots(slot->end_json);
  if (!parsed) return err(status::corrupt);
  return *parsed;
}

result<convert_plan> client::convert_plan_of(const std::string& root, const std::string& rel, std::string* why) {
  if ((st_->caps.ops & kConvertOp) == 0) return err(status::unsupported_format);
  open_request r;
  r.kind = op::convert;
  r.root = root;
  r.rel = rel;
  r.segment = -1;
  auto slot = st_->open_slot(r);
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  auto done = finish(st_, slot, r.id, nullptr);
  st_->remove(r.id);
  if (!done) return err(done.error());
  if (*done == end_code::unsupported) {
    if (why) {
      const auto doc = json::parse(slot->end_json, 2);
      const std::string* w = doc ? doc->str("why") : nullptr;
      *why = w ? *w : std::string();
    }
    return err(status::unsupported_format);
  }
  if (*done == end_code::not_found) return err(status::not_found);
  if (*done != end_code::ok) return err(*done == end_code::error ? status::io : status::permission_denied);
  auto parsed = parse_convert_plan(slot->end_json);
  if (!parsed) return err(status::corrupt);
  return *parsed;
}

result<std::unique_ptr<client::read_stream>> client::convert_segment(const std::string& root, const std::string& rel,
                                                                     std::uint32_t k, std::uint32_t window) {
  if ((st_->caps.ops & kConvertOp) == 0) return err(status::unsupported_format);
  open_request r;
  r.kind = op::convert;
  r.root = root;
  r.rel = rel;
  r.segment = k;
  r.credit = std::min(window, kMaxStreamCredit);
  auto slot = st_->open_slot(r);
  slot->window = r.credit;
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  std::unique_ptr<read_stream> rs(new read_stream());
  rs->st_ = std::make_shared<read_stream::state>();
  rs->st_->c = st_;
  rs->st_->slot = std::move(slot);
  rs->st_->id = r.id;
  return rs;
}

result<std::unique_ptr<client::read_stream>> client::thumb(const std::string& root, const std::string& rel,
                                                          std::uint32_t edge, std::uint32_t window) {
  if ((st_->caps.ops & kThumbOp) == 0) return err(status::unsupported_format);
  open_request r;
  r.kind = op::thumb;
  r.root = root;
  r.rel = rel;
  r.edge = std::clamp(edge, kMinThumbEdge, kMaxThumbEdge);
  r.credit = std::min(window, kMaxStreamCredit);
  auto slot = st_->open_slot(r);
  slot->window = r.credit;
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  std::unique_ptr<read_stream> rs(new read_stream());
  rs->st_ = std::make_shared<read_stream::state>();
  rs->st_->c = st_;
  rs->st_->slot = std::move(slot);
  rs->st_->id = r.id;
  return rs;
}

result<stat_info> client::stat(const std::string& root, const std::string& rel, end_code* code, bool meta) {
  if (meta && (st_->caps.ops & kWriteOp) == 0) return err(status::unsupported_format);
  open_request r;
  r.kind = op::stat;
  r.meta = meta;
  r.root = root;
  r.rel = rel;
  auto slot = st_->open_slot(r);
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  auto done = finish(st_, slot, r.id, code);
  st_->remove(r.id);
  if (!done) return err(done.error());
  if (*done == end_code::not_found) return err(status::not_found);
  if (*done != end_code::ok) return err(status::permission_denied);
  auto parsed = parse_stat(slot->end_json);
  if (!parsed) return err(status::corrupt);
  return *parsed;
}

result<std::vector<list_entry>> client::list(const std::string& root, const std::string& rel, end_code* code,
                                             bool meta, bool* truncated) {
  if (meta && (st_->caps.ops & kWriteOp) == 0) return err(status::unsupported_format);
  open_request r;
  r.kind = op::list;
  r.meta = meta;
  r.root = root;
  r.rel = rel;
  r.credit = 1024 * 1024;
  auto slot = st_->open_slot(r);
  {
    std::lock_guard lock(slot->m);
    slot->collecting = true;
    slot->window = r.credit;
  }
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  auto done = finish(st_, slot, r.id, code);
  st_->remove(r.id);
  if (!done) return err(done.error());
  if (*done == end_code::not_found) return err(status::not_found);
  if (*done != end_code::ok) return err(status::permission_denied);
  auto parsed = parse_listing(slot->collected);
  if (!parsed) return err(status::corrupt);
  if (truncated) {
    const auto doc = json::parse(slot->end_json, 4);
    *truncated = doc && doc->boolean("truncated").value_or(false);
  }
  return *parsed;
}

bool client::has_albums() const noexcept { return (st_->caps.ops & kAlbumsOp) != 0; }

result<client::albums_answer> client::albums(std::int64_t since, const std::string& put, end_code* code) {
  if (!has_albums()) return err(status::unsupported_format);
  open_request r;
  r.kind = op::albums;
  r.since = since;
  r.put = put;
  r.credit = 4 * 1024 * 1024;
  auto slot = st_->open_slot(r);
  {
    std::lock_guard lock(slot->m);
    slot->collecting = true;
    slot->window = r.credit;
  }
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  auto done = finish(st_, slot, r.id, code);
  st_->remove(r.id);
  if (!done) return err(done.error());
  if (*done == end_code::refused) return err(status::permission_denied);
  if (*done != end_code::ok) return err(status::invalid_arg);
  albums_answer a;
  const auto doc = json::parse(slot->end_json, 4);
  a.rev = doc ? doc->integer("count").value_or(0) : 0;
  a.state.assign(slot->collected.begin(), slot->collected.end());
  return a;
}

result<client::write_done> client::write(const std::string& root, const std::string& rel, std::uint64_t size,
                                         const std::string& hash_hex, std::uint64_t at, const read_fn& read,
                                         const std::function<void(std::uint64_t)>& progress,
                                         const std::atomic<bool>* cancel, write_refused* why, bool meta,
                                         std::int64_t taken, const std::string& asset) {
  if (why) *why = {};
  if ((st_->caps.ops & kWriteOp) == 0) return err(status::unsupported_format);
  open_request r;
  r.kind = op::write;
  r.root = root;
  r.rel = rel;
  r.at = at;
  r.size = size;
  r.hash = hash_hex;
  r.meta = meta;
  r.taken = meta ? kNoTime : taken;
  if (!meta && asset.size() <= kMaxAssetBytes) r.asset = asset;
  auto slot = st_->open_slot(r);
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  struct removed {
    const std::shared_ptr<state>& st;
    std::uint32_t id;
    ~removed() { st->remove(id); }
  } on_exit{st_, r.id};
  const auto gone = [&] { return st_->closing.load() || st_->ch->closed(); };
  const auto cancelled = [&] { return cancel && cancel->load(); };
  std::vector<std::uint8_t> buf(kDataHeaderBytes + kBulkChunk);
  std::uint64_t offset = at;
  // Silence for this long, with bytes owed either way, is a dead link.
  auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRequestMs);
  while (offset < size) {
    std::uint64_t may = 0;
    {
      std::unique_lock lock(slot->m);
      while (slot->send_credit == 0 && !slot->ended) {
        if (gone()) return err(status::io);
        if (cancelled()) break;
        if (slot->cv.wait_for(lock, std::chrono::milliseconds(200)) == std::cv_status::timeout &&
            std::chrono::steady_clock::now() >= until) {
          lock.unlock();
          (void)st_->ch->send(msg::stream_cancel, encode_cancel(r.id));
          return err(status::timeout);
        }
      }
      if (slot->ended) break;  // refused, or already there
      may = slot->send_credit;
    }
    if (cancelled()) {
      (void)st_->ch->send(msg::stream_cancel, encode_cancel(r.id));
      return err(status::cancelled);
    }
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>({may, kBulkChunk, size - offset}));
    auto got = read(offset, std::span<std::uint8_t>(buf).subspan(kDataHeaderBytes, want));
    if (!got || *got == 0) {
      // The phone's file went or shrank: the service keeps what it had.
      (void)st_->ch->send(msg::stream_cancel, encode_cancel(r.id));
      return err(got ? status::io : got.error());
    }
    put_data_header(std::span<std::uint8_t, kDataHeaderBytes>(buf.data(), kDataHeaderBytes), r.id, offset);
    if (auto s = st_->ch->send(msg::stream_data, std::span<const std::uint8_t>(buf).first(kDataHeaderBytes + *got)); !s) {
      return err(s.error());
    }
    offset += *got;
    {
      std::lock_guard lock(slot->m);
      slot->send_credit -= *got;
    }
    until = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRequestMs);
    if (progress) progress(offset);
  }
  // Everything is sent: the service flushes, hashes and renames, which on a big
  // file takes a while. Wait while the link lives (the cancel still ends the wait).
  {
    std::unique_lock lock(slot->m);
    while (!slot->ended) {
      if (gone()) return err(status::io);
      if (cancelled()) return err(status::cancelled);
      slot->cv.wait_for(lock, std::chrono::milliseconds(200));
    }
  }
  const auto doc = json::parse(slot->end_json, 4);
  if (*slot->ended == end_code::ok) {
    const std::string* name = doc ? doc->str("name") : nullptr;
    if (!name) return err(status::corrupt);
    return write_done{*name, doc->boolean("existing").value_or(false), doc->boolean("stamped").value_or(true)};
  }
  if (why && doc) {
    if (const std::string* w = doc->str("why")) why->why = *w;
    if (const auto have = doc->integer("have"); have && *have >= 0) why->have = static_cast<std::uint64_t>(*have);
  }
  switch (*slot->ended) {
    case end_code::refused:
      return err(status::permission_denied);
    case end_code::not_found:
      return err(status::not_found);
    case end_code::error:
      return err(why && why->why == kWhyHash ? status::corrupt : status::io);
    case end_code::unsupported:
      return err(status::unsupported_format);
    default:
      return err(status::invalid_arg);
  }
}

client::change_why client::change_why_of(std::string_view w) noexcept {
  if (w == kWhyNotAllowed) return change_why::not_allowed;
  if (w == kWhyPath) return change_why::path;
  if (w == kWhyExists) return change_why::exists;
  if (w == kWhyBusy) return change_why::busy;
  if (w == kWhyName) return change_why::name;
  if (w == kWhyLimit) return change_why::limit;
  if (w == kWhyFull) return change_why::full;
  if (w == kWhyOffline) return change_why::offline;
  if (w == kWhyHash) return change_why::hash;
  if (w == kWhyOffset) return change_why::offset;
  return change_why::failed;
}

bool client::changes_files() const noexcept { return (st_->caps.ops & kChangeOps) == kChangeOps; }

namespace {

// A stream_end's refusal as a status, `why` filled from its JSON.
status refusal_status(end_code code, std::string_view json_text, client::change_refused* why) {
  client::change_refused out;
  const auto doc = json::parse(json_text, 4);
  if (const std::string* w = doc ? doc->str("why") : nullptr) out.word = *w;
  if (const auto have = doc ? doc->integer("have") : std::nullopt; have && *have >= 0) {
    out.have = static_cast<std::uint64_t>(*have);
  }
  status e = status::io;
  switch (code) {
    case end_code::refused:
      out.why = out.word.empty() ? client::change_why::not_allowed : client::change_why_of(out.word);
      e = status::permission_denied;
      break;
    case end_code::not_found:
      out.why = out.word == kWhyOffline ? client::change_why::offline : client::change_why::not_found;
      e = status::not_found;
      break;
    case end_code::unsupported:
      out.why = client::change_why::unsupported;
      e = status::unsupported_format;
      break;
    default:
      out.why = out.word == kWhyHash ? client::change_why::hash : client::change_why::failed;
      e = out.why == client::change_why::hash ? status::corrupt : status::io;
      break;
  }
  if (why) *why = std::move(out);
  return e;
}

}  // namespace

result<client::change_done> client::add(const std::string& root, const std::string& rel, std::uint64_t size,
                                        const std::string& hash_hex, std::uint64_t at, const read_fn& read,
                                        const std::function<void(std::uint64_t)>& progress,
                                        const std::atomic<bool>* cancel, change_refused* why,
                                        std::int64_t taken, const std::string& asset) {
  if (why) *why = {};
  if (!changes_files() || (st_->caps.ops & kWriteOp) == 0) {
    if (why) why->why = change_why::unsupported;
    return err(status::unsupported_format);
  }
  write_refused refused;
  auto done = write(root, rel, size, hash_hex, at, read, progress, cancel, &refused, false, taken, asset);
  if (done) return change_done{done->name, done->existing, done->stamped};
  if (why) {
    why->word = refused.why;
    why->have = refused.have;
    switch (done.error()) {
      case status::permission_denied:
        why->why = refused.why.empty() ? change_why::not_allowed : change_why_of(refused.why);
        break;
      case status::not_found: why->why = refused.why == kWhyOffline ? change_why::offline : change_why::not_found; break;
      case status::corrupt: why->why = change_why::hash; break;
      case status::unsupported_format: why->why = change_why::unsupported; break;
      case status::cancelled: why->why = change_why::none; break;
      default: why->why = change_why::failed; break;
    }
  }
  return err(done.error());
}

// One change request: sent, then its stream_end awaited for as long as the link lives.
result<client::change_done> client::change(open_request& r, std::uint32_t needs, change_refused* why) {
  if (why) *why = {};
  if ((st_->caps.ops & needs) == 0) {
    if (why) why->why = change_why::unsupported;
    return err(status::unsupported_format);
  }
  auto slot = st_->open_slot(r);
  struct removed {
    const std::shared_ptr<state>& st;
    std::uint32_t id;
    ~removed() { st->remove(id); }
  } on_exit{st_, r.id};
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) {
    if (why) why->why = change_why::failed;
    return err(s.error());
  }
  std::unique_lock lock(slot->m);
  while (!slot->ended) {
    if (st_->closing.load() || st_->ch->closed()) {
      if (why) why->why = change_why::failed;
      return err(status::io);
    }
    slot->cv.wait_for(lock, std::chrono::milliseconds(200));
  }
  const end_code code = *slot->ended;
  const std::string text = slot->end_json;
  lock.unlock();
  if (code != end_code::ok) return err(refusal_status(code, text, why));
  const auto doc = json::parse(text, 4);
  const std::string* where = doc ? doc->str(r.kind == op::remove ? "trash" : "name") : nullptr;
  if (!where) {
    if (why) why->why = change_why::failed;
    return err(status::corrupt);
  }
  return change_done{*where, doc->boolean("existing").value_or(false)};
}

bool client::claims_offered() const noexcept { return (st_->caps.ops & kClaimsOp) != 0; }

result<claims_reply> client::claims(const std::string& root, const std::vector<asset_ref>& asks,
                                    const std::vector<asset_ref>& drops) {
  if (!claims_offered()) return err(status::unsupported_format);
  if (asks.size() > kMaxClaimsAtOnce || drops.size() > kMaxClaimsAtOnce) return err(status::invalid_arg);
  open_request r;
  r.kind = op::claims;
  r.root = root;
  r.asks = asks;
  r.drops = drops;
  // One request is at most kMaxRequestBytes (a longer one ends the session): drops go first, as
  // they lapse by themselves (kClaimSeconds); asks that still do not fit are refused, and the
  // caller goes on as if alone for them.
  while (encode_open(r).size() > kMaxRequestBytes + 4 && !r.drops.empty()) r.drops.pop_back();
  if (encode_open(r).size() > kMaxRequestBytes + 4) return err(status::invalid_arg);
  auto slot = st_->open_slot(r);
  struct removed {
    const std::shared_ptr<state>& st;
    std::uint32_t id;
    ~removed() { st->remove(id); }
  } on_exit{st_, r.id};
  if (auto s = st_->ch->send(msg::stream_open, encode_open(r)); !s) return err(s.error());
  std::unique_lock lock(slot->m);
  // The service may hash a few files to answer (kHashBytesAtOnce at most): longer than a list.
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(kClaimsMs);
  while (!slot->ended) {
    if (st_->closing.load() || st_->ch->closed()) return err(status::io);
    if (std::chrono::steady_clock::now() >= until) return err(status::timeout);
    slot->cv.wait_for(lock, std::chrono::milliseconds(200));
  }
  const end_code code = *slot->ended;
  const std::string text = slot->end_json;
  lock.unlock();
  switch (code) {
    case end_code::ok: break;
    case end_code::unsupported: return err(status::unsupported_format);
    case end_code::refused: return err(status::permission_denied);
    case end_code::not_found: return err(status::not_found);
    default: return err(status::io);
  }
  auto reply = parse_claims_json(text, asks.size());
  if (!reply) return err(status::corrupt);
  return std::move(*reply);
}

result<client::change_done> client::make_folder(const std::string& root, const std::string& rel, change_refused* why) {
  open_request r;
  r.kind = op::mkdir;
  r.root = root;
  r.rel = rel;
  return change(r, kMkdirOp, why);
}

result<client::change_done> client::move(const std::string& root, const std::string& rel, const std::string& to_root,
                                         const std::string& to_rel, change_refused* why) {
  open_request r;
  r.kind = op::move;
  r.root = root;
  r.rel = rel;
  r.to_root = to_root;
  r.to_rel = to_rel;
  return change(r, kMoveOp, why);
}

result<client::change_done> client::remove(const std::string& root, const std::string& rel, change_refused* why) {
  open_request r;
  r.kind = op::remove;
  r.root = root;
  r.rel = rel;
  return change(r, kDeleteOp, why);
}

result<client::change_done> client::restore(const std::string& root, const std::string& trash_rel,
                                            const std::string& to_rel, change_refused* why) {
  open_request r;
  r.kind = op::restore;
  r.root = root;
  r.rel = trash_rel;
  r.to_rel = to_rel;
  return change(r, kRestoreOp, why);
}

bool client::restores_files() const noexcept { return (st_->caps.ops & kRestoreOp) != 0; }

result<std::string> client::admin(const std::string& request_json, end_code* code, std::string* refusal) {
  open_request r;
  auto slot = st_->open_slot(r);
  if (auto s = st_->ch->send(msg::serve_admin, encode_admin(r.id, request_json)); !s) {
    st_->remove(r.id);
    return err(s.error());
  }
  auto done = finish(st_, slot, r.id, code);
  st_->remove(r.id);
  if (refusal) {
    std::lock_guard lock(slot->m);
    *refusal = slot->end_json;
  }
  if (!done) return err(done.error());
  switch (*done) {
    case end_code::ok:
      return slot->end_json;
    case end_code::not_found:
      return err(status::not_found);
    case end_code::bad_request:
      return err(status::invalid_arg);
    case end_code::too_many:
      return err(status::busy);
    case end_code::error:
      return err(status::io);
    default:
      return err(status::permission_denied);
  }
}

namespace {

template <std::size_t N>
std::optional<std::array<std::uint8_t, N>> from_hex(const std::string* s) {
  if (!s || s->size() != N * 2) return std::nullopt;
  std::array<std::uint8_t, N> out{};
  std::size_t len = 0;
  if (sodium_hex2bin(out.data(), out.size(), s->data(), s->size(), nullptr, &len, nullptr) != 0 || len != N) return std::nullopt;
  return out;
}

template <std::size_t N>
std::string to_hex(const std::array<std::uint8_t, N>& b) {
  std::string out(N * 2, '0');
  sodium_bin2hex(out.data(), out.size() + 1, b.data(), b.size());
  return out;
}

// A challenge's salt, cost and nonce, signed for this channel: the "sig" hex.
// nullopt: not a challenge, a cost this side will not pay, or no signer.
std::optional<std::string> sign_challenge(const json::value& doc, const channel& ch, const std::array<std::uint8_t, 32>& me,
                                          const client::derive_fn& derive, std::uint64_t min_ops, std::uint64_t min_mem) {
  const auto salt = from_hex<owner::kSaltBytes>(doc.str("salt"));
  const auto nonce = from_hex<32>(doc.str("nonce"));
  const auto ops = doc.integer("ops");
  const auto mem = doc.integer("mem");
  const auto service = ch.peer_key();
  if (!salt || !nonce || !ops || !mem || *ops <= 0 || *mem <= 0 || !service || !derive) return std::nullopt;
  if (!owner::sane_cost(static_cast<std::uint64_t>(*ops), static_cast<std::uint64_t>(*mem))) return std::nullopt;
  if (static_cast<std::uint64_t>(*ops) < min_ops || static_cast<std::uint64_t>(*mem) < min_mem) return std::nullopt;
  const auto s = derive(*salt, static_cast<std::uint64_t>(*ops), static_cast<std::uint64_t>(*mem));
  if (!s) return std::nullopt;
  return to_hex(owner::sign(*s, std::span<const std::uint8_t, owner::kBindingBytes>(ch.handshake_hash()), *nonce, *service, me));
}

std::string set_json(const owner::verifier& v) {
  json::writer w;
  w.begin_object().key("set").begin_object();
  w.key("salt").string(to_hex(v.salt));
  w.key("ops").integer(static_cast<std::int64_t>(v.ops));
  w.key("mem").integer(static_cast<std::int64_t>(v.mem));
  w.key("pk").string(to_hex(v.pk));
  w.end_object().end_object();
  return w.take();
}

std::string why_of(const message& m) {
  if (m.type != msg::cancel) return {};
  const auto doc = json::parse(m.text(), 2);
  const std::string* why = doc ? doc->str("why") : nullptr;
  return why ? *why : std::string();
}

}  // namespace

result<std::string> client::unlock(const derive_fn& derive, std::string* refusal, std::uint64_t min_ops,
                                   std::uint64_t min_mem) {
  if (refusal) refusal->clear();
  end_code code = end_code::error;
  auto challenge = admin("{\"do\":\"challenge\"}", &code, refusal);
  if (!challenge) return challenge;
  const auto doc = json::parse(*challenge, 2);
  const auto sig = doc ? sign_challenge(*doc, *st_->ch, st_->device_public, derive, min_ops, min_mem) : std::nullopt;
  if (!sig) {
    // Not signed here: a cost below the floor, or no key for this salt. The
    // challenge itself is no refusal.
    if (refusal) *refusal = "{\"why\":\"cost\"}";
    return err(status::corrupt);
  }
  json::writer w;
  w.begin_object().key("do").string("unlock").key("sig").string(*sig).end_object();
  return admin(w.str(), &code, refusal);
}

result<claim_answer> claim(std::shared_ptr<link> l, const std::array<std::uint8_t, 32>& key,
                           const std::array<std::uint8_t, 32>& device_key, const std::string& name,
                           const std::function<bool(std::string_view nonce)>& prove,
                           std::chrono::steady_clock::time_point deadline, const claim_passphrase* pass,
                           std::string* why) {
  if (why) why->clear();
  const auto left_ms = [&] {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    return static_cast<int>(std::max<std::int64_t>(1, ms));  // at least 1: the channel reads 0 as one poll and returns at once
  };
  channel::options opts;
  opts.access_key = key;
  opts.static_key = device_key;
  auto ch = channel::open_library(l, "0000000000000000", name, opts);
  if (!ch) return err(status::permission_denied);  // silence: owned, not its network, or no token here
  if (pass && pass->service_key && (*ch)->peer_key() != pass->service_key) {
    if (why) *why = "wrong-service";  // nothing said to it, not even the name
    (*ch)->shutdown();
    return err(status::permission_denied);
  }
  json::writer w;
  w.begin_object().key("name").string(name);
  if (pass) w.key("passphrase").integer(1);
  w.end_object();
  (void)(*ch)->send(msg::serve_claim, w.str());
  message m;
  if (auto r = (*ch)->receive(m, std::min(kAnswerMs, left_ms())); !r) return err(status::permission_denied);
  if (m.type != msg::serve_claim_check) return err(status::permission_denied);
  const auto check = json::parse(m.text(), 4);
  const std::string* nonce = check ? check->str("nonce") : nullptr;
  if (!nonce || nonce->size() != 64 || !prove || !prove(*nonce)) {
    (*ch)->shutdown();
    return err(status::permission_denied);
  }
  (void)(*ch)->send(msg::serve_claim, w.str());
  if (auto r = (*ch)->receive(m, left_ms()); !r) {
    // The proof is on the share: the service may have taken it, whatever
    // happened to its answer. The caller claims once more to find out.
    return err(status::timeout);
  }
  bool stepped = false;
  if (pass && m.type == msg::serve_claim_challenge) {
    // Past the write proof: the passphrase step (§3.3).
    const auto doc = json::parse(m.text(), 2);
    const std::string* state = doc ? doc->str("passphrase") : nullptr;
    std::optional<std::string> answer;
    if (state && *state == "set") {
      std::array<std::uint8_t, 32> me{};
      crypto_scalarmult_base(me.data(), device_key.data());
      if (const auto sig = sign_challenge(*doc, **ch, me, pass->sign, pass->min_ops, pass->min_mem)) {
        json::writer a;
        a.begin_object().key("sig").string(*sig).end_object();
        answer = a.take();
      }
    } else if (state && *state == "none" && pass->set) {
      answer = set_json(*pass->set);
    }
    if (!answer) {
      if (why) *why = state && *state == "none" ? "no-passphrase" : "cost";
      (*ch)->shutdown();
      return err(status::permission_denied);
    }
    (void)(*ch)->send(msg::serve_claim, *answer);
    if (auto r = (*ch)->receive(m, left_ms()); !r) return err(status::timeout);
    stepped = true;
  }
  if (m.type != msg::serve_claimed) {
    if (why) *why = why_of(m);
    return err(status::permission_denied);
  }
  const auto doc = json::parse(m.text(), 6);
  const std::string* access = doc ? doc->str("access_key") : nullptr;
  const auto parsed = access ? parse_key_hex(*access) : std::nullopt;
  const auto peer = (*ch)->peer_key();
  if (!parsed || !peer) return err(status::corrupt);
  claim_answer out;
  out.access_key = *parsed;
  out.identity = *peer;
  out.passphrase_step = stepped;
  return out;
}

}  // namespace mv::driftwire::serve
