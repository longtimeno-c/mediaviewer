// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "wire/serve_wire.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <set>


#include <climits>
#include <cstdint>

#include "core/json.h"
#include "wire/net.h"

namespace mv::driftwire::serve {

namespace {

constexpr std::array<std::pair<op, const char*>, 16> kOps = {{{op::roots, "roots"},
                                                             {op::list, "list"},
                                                             {op::stat, "stat"},
                                                             {op::read_range, "read_range"},
                                                             {op::admin, "admin"},
                                                             {op::upgrade, "upgrade"},
                                                             {op::write, "write"},
                                                             {op::convert, "convert"},
                                                             {op::mkdir, "mkdir"},
                                                             {op::move, "move"},
                                                             {op::remove, "delete"},
                                                             {op::writes_at_once, "writes_at_once"},
                                                             {op::claims, "claims"},
                                                             {op::albums, "albums"},
                                                             {op::thumb, "thumb"},
                                                             {op::restore, "restore"}}};

void write_refs(json::writer& w, const char* key, const std::vector<asset_ref>& refs) {
  if (refs.empty()) return;
  w.key(key).begin_array();
  for (const auto& r : refs) w.begin_object().key("a").string(r.asset).key("n").string(r.name).end_object();
  w.end_array();
}

// nullopt: not a list of well-formed refs (at most kMaxClaimsAtOnce).
std::optional<std::vector<asset_ref>> read_refs(const json::value& doc, const char* key) {
  std::vector<asset_ref> out;
  const json::value* a = doc.find(key);
  if (!a) return out;
  if (a->k != json::kind::array || a->a.size() > kMaxClaimsAtOnce) return std::nullopt;
  for (const auto& v : a->a) {
    const std::string* asset = v.str("a");
    const std::string* name = v.str("n");
    if (!asset || !name || asset->empty() || asset->size() > kMaxAssetBytes || name->empty() ||
        name->size() > kMaxWriteName) {
      return std::nullopt;
    }
    out.push_back({*asset, *name});
  }
  return out;
}

bool lower_hex64(std::string_view s) noexcept {
  return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

void put_u32(std::uint8_t* p, std::uint32_t v) noexcept {
  for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
void put_u64(std::uint8_t* p, std::uint64_t v) noexcept {
  for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
std::uint32_t get_u32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
         static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}
std::uint64_t get_u64(const std::uint8_t* p) noexcept {
  std::uint64_t v = 0;
  for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
  return v;
}

void write_ops(json::writer& w, std::uint32_t ops) {
  w.key("ops").begin_array();
  for (const auto& [o, name] : kOps) {
    if (ops & op_bit(o)) w.string(name);
  }
  w.end_array();
}

std::uint32_t read_ops(const json::value& doc) {
  const json::value* a = doc.find("ops");
  if (!a || a->k != json::kind::array) return 0;
  std::uint32_t ops = 0;
  for (const auto& v : a->a) {
    if (v.k != json::kind::string) continue;
    if (const auto o = parse_op(v.s)) ops |= op_bit(*o);
  }
  return ops;
}

bool in_range(const std::optional<std::int64_t>& v, std::int64_t lo, std::int64_t hi) noexcept {
  return v && *v >= lo && *v <= hi;
}

}  // namespace

const char* op_name(op o) noexcept {
  for (const auto& [k, name] : kOps) {
    if (k == o) return name;
  }
  return "";
}

std::optional<op> parse_op(std::string_view name) noexcept {
  for (const auto& [k, n] : kOps) {
    if (name == n) return k;
  }
  return std::nullopt;
}

std::string hello_json(std::uint32_t ops) {
  json::writer w;
  w.begin_object().key("v").integer(kVersion).key("min").integer(kMinVersion);
  write_ops(w, ops);
  w.end_object();
  return w.take();
}

std::optional<hello_msg> parse_hello(std::string_view text) {
  if (text.size() > kMaxRequestBytes) return std::nullopt;
  const auto doc = json::parse(text, 4);
  if (!doc) return std::nullopt;
  const auto v = doc->integer("v");
  const auto min = doc->integer("min");
  if (!in_range(v, 1, 1 << 16) || !in_range(min, 1, *v)) return std::nullopt;
  hello_msg h;
  h.version = static_cast<std::uint32_t>(*v);
  h.min_version = static_cast<std::uint32_t>(*min);
  h.ops = read_ops(*doc);
  return h;
}

bool is_storage_word(std::string_view w) noexcept {
  return w == "degraded" || w == "rebuilding" || w == "offline" || w == "failing";
}

const char* storage_words(std::string_view w) noexcept {
  if (w == "degraded") return "Your server's mirror lost a drive. Your files are safe until another one fails: replace it soon.";
  if (w == "rebuilding") return "Your server is rebuilding its mirror onto a new drive.";
  if (w == "offline") return "Your server's combined drive is offline: some of its drives are not there.";
  if (w == "failing") return "A drive in your server reports it is failing. Replace it soon.";
  return "";
}

std::string caps_json(std::uint32_t version, std::uint32_t ops, std::string_view owner_fields) {
  json::writer w;
  w.begin_object().key("v").integer(version);
  write_ops(w, ops);
  w.key("chunk").integer(static_cast<std::int64_t>(kInteractiveChunk));
  w.key("bulk_chunk").integer(static_cast<std::int64_t>(kBulkChunk));
  w.end_object();
  std::string out = w.take();
  if (!owner_fields.empty()) {
    out.pop_back();
    out.append(",").append(owner_fields).append("}");
  }
  return out;
}

std::optional<caps_msg> parse_caps(std::string_view text) {
  if (text.size() > kMaxRequestBytes) return std::nullopt;
  const auto doc = json::parse(text, 4);
  if (!doc) return std::nullopt;
  const auto v = doc->integer("v");
  const auto chunk = doc->integer("chunk");
  const auto bulk = doc->integer("bulk_chunk");
  if (!in_range(v, 1, 1 << 16) || !in_range(chunk, 1, static_cast<std::int64_t>(kBulkChunk)) ||
      !in_range(bulk, 1, static_cast<std::int64_t>(kBulkChunk))) {
    return std::nullopt;
  }
  caps_msg c;
  c.version = static_cast<std::uint32_t>(*v);
  c.ops = read_ops(*doc);
  c.chunk = static_cast<std::uint32_t>(*chunk);
  c.bulk_chunk = static_cast<std::uint32_t>(*bulk);
  if (const json::value* f = doc->find("features"); f && f->k == json::kind::array) {
    for (const auto& e : f->a) {
      if (e.k == json::kind::string && e.s.size() <= 32 && c.features.size() < 16) c.features.push_back(e.s);
    }
  }
  if (const std::string* p = doc->str("passphrase"); p && p->size() <= 16) c.passphrase = *p;
  if (const std::string* s = doc->str("storage"); s && is_storage_word(*s)) c.storage = *s;
  if (const json::value* g = doc->find("grant"); g && g->k == json::kind::object) {
    const auto expires = g->integer("expires");
    if (expires && *expires >= 0) {
      c.has_grant = true;
      c.grant_expires = *expires;
      c.grant_scoped = g->boolean("scoped") == true;
    }
  }
  if (const std::string* r = doc->str(kCapsRole); r && (*r == "view" || *r == "change" || *r == "admin")) c.role = *r;
  if (const std::string* a = doc->str(kCapsAdminRefused);
      a && (*a == "not-computer" || *a == "limited" || *a == "guest")) {
    c.admin_refused = *a;
  }
  c.lock = doc->boolean(kCapsLock) == true;
  if (const json::value* p = doc->find(kCapsLockPin); p && c.lock) c.lock_pin = lock_pin::parse_value(*p);
  if (const json::value* a = doc->find(kCapsAddresses); a && a->k == json::kind::object) {
    // Each on its own: one that is not an address is dropped, never the others.
    const auto take = [&](const char* k, std::string& into) {
      std::string host;
      std::uint16_t port = 0;
      const std::string* v = a->str(k);
      if (v && v->size() <= kMaxAddressBytes && parse_relay_address(*v, host, port)) into = *v;
    };
    take("local", c.local);
    take("public", c.public_name);
    take("relay", c.relay);
  }
  if (const json::value* sh = doc->find(kCapsShare); sh && sh->k == json::kind::object) {
    const std::string* u = sh->str("user");
    const std::string* p = sh->str("password");
    if (u && p && !u->empty() && u->size() <= 20 && !p->empty() && p->size() <= 256) {
      c.share_user = *u;
      c.share_password = *p;
    }
  }
  if (const auto u = doc->integer(kCapsUdp); u && *u > 0 && *u <= 65535) c.udp = static_cast<std::uint16_t>(*u);
  return c;
}

caps_msg::~caps_msg() { sodium_memzero(share_password.data(), share_password.size()); }

std::vector<std::uint8_t> encode_open(const open_request& r) {
  json::writer w;
  w.begin_object().key("op").string(op_name(r.kind));
  if (!r.root.empty()) w.key("root").string(r.root);
  if (!r.rel.empty()) w.key("rel").string(r.rel);
  if (r.kind == op::read_range) {
    w.key("at").integer(static_cast<std::int64_t>(r.at));
    if (r.length != UINT64_MAX) w.key("len").integer(static_cast<std::int64_t>(r.length));
    if (r.bulk) w.key("bulk").boolean(true);
  }
  if (r.kind == op::write) {
    w.key("at").integer(static_cast<std::int64_t>(r.at));
    w.key("size").integer(static_cast<std::int64_t>(r.size));
    w.key("hash").string(r.hash);
    if (r.taken != kNoTime) w.key("taken").integer(r.taken);
    if (!r.asset.empty()) w.key("asset").string(r.asset);
  }
  if (r.kind == op::claims) {
    write_refs(w, "ask", r.asks);
    write_refs(w, "drop", r.drops);
  }
  if (r.kind == op::convert) w.key("seg").integer(r.segment);
  if (r.kind == op::thumb) w.key("edge").integer(r.edge);
  if (r.kind == op::move) w.key("to_root").string(r.to_root).key("to_rel").string(r.to_rel);
  if (r.kind == op::albums) {
    w.key("since").integer(r.since);
    if (!r.put.empty()) w.key("put").string(r.put);
  }
  if (r.kind == op::restore) w.key("to_rel").string(r.to_rel);
  if (r.meta) w.key("meta").boolean(true);
  if (r.credit != 0) w.key("credit").integer(static_cast<std::int64_t>(r.credit));
  w.end_object();
  const std::string text = w.take();
  std::vector<std::uint8_t> out(4 + text.size());
  put_u32(out.data(), r.id);
  std::memcpy(out.data() + 4, text.data(), text.size());
  return out;
}

std::optional<open_request> parse_open(std::span<const std::uint8_t> body, bool& unknown_op) {
  unknown_op = false;
  if (body.size() < 4 || body.size() - 4 > kMaxRequestBytes) return std::nullopt;
  open_request r;
  r.id = get_u32(body.data());
  if (r.id == 0) return std::nullopt;
  const std::string_view text(reinterpret_cast<const char*>(body.data() + 4), body.size() - 4);
  const auto doc = json::parse(text, 4);
  if (!doc) return std::nullopt;
  const std::string* name = doc->str("op");
  if (!name) return std::nullopt;
  const auto o = parse_op(*name);
  if (!o) {
    unknown_op = true;
    return r;  // answered on its own stream
  }
  r.kind = *o;
  if (const auto* root = doc->str("root")) r.root = *root;
  if (const auto* rel = doc->str("rel")) r.rel = *rel;
  if (const json::value* c = doc->find("credit")) {
    if (c->k != json::kind::number || !c->is_integer || c->i < 0 || c->i > kMaxStreamCredit) return std::nullopt;
    r.credit = static_cast<std::uint32_t>(c->i);
  }
  r.length = UINT64_MAX;
  if (r.kind == op::read_range) {
    const auto at = doc->integer("at");
    if (!in_range(at, 0, static_cast<std::int64_t>(kMaxFileBytes))) return std::nullopt;
    r.at = static_cast<std::uint64_t>(*at);
    if (doc->find("len")) {
      const auto len = doc->integer("len");
      if (!in_range(len, 0, static_cast<std::int64_t>(kMaxFileBytes))) return std::nullopt;
      r.length = static_cast<std::uint64_t>(*len);
    }
    if (doc->find("bulk") && !doc->boolean("bulk")) return std::nullopt;
    r.bulk = doc->boolean("bulk").value_or(false);
  }
  if (r.kind == op::write) {
    const auto at = doc->integer("at");
    const auto size = doc->integer("size");
    const std::string* hash = doc->str("hash");
    if (!in_range(size, 0, static_cast<std::int64_t>(kMaxFileBytes)) || !in_range(at, 0, *size) || !hash ||
        !lower_hex64(*hash) || r.rel.empty()) {
      return std::nullopt;
    }
    r.at = static_cast<std::uint64_t>(*at);
    r.size = static_cast<std::uint64_t>(*size);
    r.hash = *hash;
    // A time no file can carry is left out, not a reason to refuse the photo.
    if (const auto taken = doc->integer("taken"); in_range(taken, kMinTaken, kMaxTaken)) r.taken = *taken;
    // An identity that could not be one is left out: the file is still taken, recorded under none.
    if (const std::string* asset = doc->str("asset"); asset && !asset->empty() && asset->size() <= kMaxAssetBytes) {
      r.asset = *asset;
    }
  }
  if (r.kind == op::claims) {
    auto asks = read_refs(*doc, "ask");
    auto drops = read_refs(*doc, "drop");
    if (!asks || !drops || r.root.empty()) return std::nullopt;
    r.asks = std::move(*asks);
    r.drops = std::move(*drops);
  }
  if (r.kind == op::convert) {
    const auto seg = doc->integer("seg");
    if (!in_range(seg, -1, kMaxConvertSegments - 1) || r.rel.empty()) return std::nullopt;
    r.segment = *seg;
  }
  if (r.kind == op::thumb) {
    const auto edge = doc->integer("edge");
    if (!in_range(edge, kMinThumbEdge, kMaxThumbEdge) || r.rel.empty()) return std::nullopt;
    r.edge = static_cast<std::uint32_t>(*edge);
  }
  if (r.kind == op::move) {
    const std::string* to_root = doc->str("to_root");
    const std::string* to_rel = doc->str("to_rel");
    if (!to_root || !to_rel) return std::nullopt;
    r.to_root = *to_root;
    r.to_rel = *to_rel;
  }
  if (r.kind == op::albums) {
    const auto since = doc->integer("since");
    if (!in_range(since, 0, std::numeric_limits<std::int64_t>::max())) return std::nullopt;
    r.since = *since;
    if (const json::value* p = doc->find("put")) {
      if (p->k != json::kind::string) return std::nullopt;
      r.put = p->s;
    }
  }
  if (r.kind == op::restore) {
    const std::string* to_rel = doc->str("to_rel");
    if (!to_rel) return std::nullopt;
    r.to_rel = *to_rel;
  }
  if (const json::value* m = doc->find("meta")) {
    if (m->k != json::kind::boolean) return std::nullopt;
    r.meta = doc->boolean("meta").value_or(false);
  }
  return r;
}

std::string claims_json(const claims_reply& r) {
  json::writer w;
  w.begin_object().key("claims").begin_array();
  for (const auto& a : r.answers) {
    w.begin_object();
    switch (a.k) {
      case asset_claim::kind::mine: w.key("s").string("mine"); break;
      case asset_claim::kind::done:
        w.key("s").string("done").key("rel").string(a.rel).key("size").integer(static_cast<std::int64_t>(a.size))
            .key("hash").string(a.hash);
        if (!a.by.empty()) w.key("by").string(a.by);
        if (a.other) w.key("other").boolean(true);
        break;
      case asset_claim::kind::busy:
        w.key("s").string("busy");
        if (!a.by.empty()) w.key("by").string(a.by);
        break;
    }
    w.end_object();
  }
  w.end_array().key("unstamped").integer(static_cast<std::int64_t>(r.unstamped)).end_object();
  return w.take();
}

std::optional<claims_reply> parse_claims_json(std::string_view text, std::size_t asked) {
  const auto doc = json::parse(text, 4);
  if (!doc) return std::nullopt;
  const json::value* a = doc->find("claims");
  if (!a || a->k != json::kind::array || a->a.size() != asked) return std::nullopt;
  claims_reply out;
  for (const auto& v : a->a) {
    const std::string* s = v.str("s");
    if (!s) return std::nullopt;
    asset_claim c;
    if (const std::string* by = v.str("by"); by && by->size() <= kMaxLabelBytes) c.by = *by;
    if (*s == "done") {
      const std::string* rel = v.str("rel");
      const std::string* hash = v.str("hash");
      const auto size = v.integer("size");
      if (!rel || !driftwire::safe_relative(*rel) || !hash || !lower_hex64(*hash) ||
          !in_range(size, 0, static_cast<std::int64_t>(kMaxFileBytes))) {
        return std::nullopt;
      }
      c.k = asset_claim::kind::done;
      c.rel = *rel;
      c.hash = *hash;
      c.size = static_cast<std::uint64_t>(*size);
      c.other = v.boolean("other").value_or(false);
    } else if (*s == "busy") {
      c.k = asset_claim::kind::busy;
    } else {
      c.by.clear();  // mine, or a word this build does not know: go on as if alone
    }
    out.answers.push_back(std::move(c));
  }
  if (const auto u = doc->integer("unstamped"); u && *u > 0) out.unstamped = static_cast<std::uint64_t>(*u);
  return out;
}

std::vector<std::uint8_t> encode_credit(std::uint32_t id, std::uint32_t bytes) {
  std::vector<std::uint8_t> out(8);
  put_u32(out.data(), id);
  put_u32(out.data() + 4, bytes);
  return out;
}

std::optional<credit_msg> parse_credit(std::span<const std::uint8_t> body) noexcept {
  if (body.size() != 8) return std::nullopt;
  return credit_msg{get_u32(body.data()), get_u32(body.data() + 4)};
}

std::vector<std::uint8_t> encode_cancel(std::uint32_t id) {
  std::vector<std::uint8_t> out(4);
  put_u32(out.data(), id);
  return out;
}

std::optional<std::uint32_t> parse_cancel(std::span<const std::uint8_t> body) noexcept {
  if (body.size() != 4) return std::nullopt;
  return get_u32(body.data());
}

void put_data_header(std::span<std::uint8_t, kDataHeaderBytes> out, std::uint32_t id, std::uint64_t offset) noexcept {
  put_u32(out.data(), id);
  put_u64(out.data() + 4, offset);
}

std::optional<data_msg> parse_data(std::span<const std::uint8_t> body) noexcept {
  if (body.size() < kDataHeaderBytes) return std::nullopt;
  data_msg d;
  d.id = get_u32(body.data());
  d.offset = get_u64(body.data() + 4);
  d.bytes = body.subspan(kDataHeaderBytes);
  return d;
}

std::vector<std::uint8_t> encode_end(std::uint32_t id, end_code code, std::string_view json) {
  std::vector<std::uint8_t> out(5 + json.size());
  put_u32(out.data(), id);
  out[4] = static_cast<std::uint8_t>(code);
  if (!json.empty()) std::memcpy(out.data() + 5, json.data(), json.size());
  return out;
}

std::optional<end_msg> parse_end(std::span<const std::uint8_t> body) noexcept {
  if (body.size() < 5 || body[4] > static_cast<std::uint8_t>(end_code::too_many)) return std::nullopt;
  end_msg e;
  e.id = get_u32(body.data());
  e.code = static_cast<end_code>(body[4]);
  e.json = std::string_view(reinterpret_cast<const char*>(body.data() + 5), body.size() - 5);
  return e;
}

std::string roots_json(std::span<const root_info> roots) {
  json::writer w;
  w.begin_object().key("roots").begin_array();
  for (const auto& r : roots) {
    w.begin_object().key("id").string(r.id).key("label").string(r.label);
    // Only on a backup folder, so a reader from before 1.1 sees exactly what it did.
    if (r.backup) w.key("backup").boolean(true).key("writable").boolean(r.writable);
    // Elsewhere only when true: a reader from before kChangeOps reads it on a backup folder alone.
    if (!r.backup && r.writable) w.key("writable").boolean(true);
    if (r.offline) w.key("offline").boolean(true);
    w.end_object();
  }
  w.end_array().end_object();
  return w.take();
}

std::optional<std::vector<root_info>> parse_roots(std::string_view text) {
  const auto doc = json::parse(text, 4);
  if (!doc) return std::nullopt;
  const json::value* a = doc->find("roots");
  if (!a || a->k != json::kind::array || a->a.size() > kMaxRoots) return std::nullopt;
  std::vector<root_info> out;
  for (const auto& v : a->a) {
    const std::string* id = v.str("id");
    const std::string* label = v.str("label");
    if (!id || !valid_id(*id) || !label || label->size() > kMaxLabelBytes) return std::nullopt;
    root_info info{*id, *label};
    info.backup = v.boolean("backup").value_or(false);
    info.writable = v.boolean("writable").value_or(false);
    info.offline = v.boolean("offline").value_or(false);
    out.push_back(std::move(info));
  }
  return out;
}

std::string stat_json(const stat_info& s) {
  json::writer w;
  w.begin_object()
      .key("size")
      .integer(static_cast<std::int64_t>(s.size))
      .key("mtime")
      .integer(s.mtime)
      .key("dir")
      .boolean(s.dir);
  if (s.has_space) {
    w.key("limit").integer(static_cast<std::int64_t>(s.limit));
    w.key("used").integer(static_cast<std::int64_t>(s.used));
    w.key("room").integer(static_cast<std::int64_t>(s.room));
  }
  w.end_object();
  return w.take();
}

std::optional<stat_info> parse_stat(std::string_view text) {
  const auto doc = json::parse(text, 4);
  if (!doc) return std::nullopt;
  const auto size = doc->integer("size");
  const auto mtime = doc->integer("mtime");
  const auto dir = doc->boolean("dir");
  if (!in_range(size, 0, static_cast<std::int64_t>(kMaxFileBytes)) || !mtime || !dir) return std::nullopt;
  stat_info s;
  s.size = static_cast<std::uint64_t>(*size);
  s.mtime = *mtime;
  s.dir = *dir;
  if (doc->find("limit")) {
    const auto limit = doc->integer("limit");
    const auto used = doc->integer("used");
    const auto room = doc->integer("room");
    if (!in_range(limit, 0, INT64_MAX) || !in_range(used, 0, INT64_MAX) || !in_range(room, 0, INT64_MAX)) return std::nullopt;
    s.has_space = true;
    s.limit = static_cast<std::uint64_t>(*limit);
    s.used = static_cast<std::uint64_t>(*used);
    s.room = static_cast<std::uint64_t>(*room);
  }
  return s;
}

std::string list_line(const list_entry& e) {
  json::writer w;
  w.begin_object().key("n").string(e.name).key("s").integer(static_cast<std::int64_t>(e.size)).key("m").integer(e.mtime);
  if (e.dir) w.key("d").boolean(true);
  w.end_object();
  std::string line = w.take();
  line.push_back('\n');
  return line;
}

std::optional<std::vector<list_entry>> parse_listing(std::string_view lines) {
  std::vector<list_entry> out;
  while (!lines.empty()) {
    const auto nl = lines.find('\n');
    if (nl == std::string_view::npos) return std::nullopt;  // cut off
    const auto doc = json::parse(lines.substr(0, nl), 4);
    if (!doc) return std::nullopt;
    const std::string* name = doc->str("n");
    const auto size = doc->integer("s");
    const auto mtime = doc->integer("m");
    if (!name || !safe_relative(*name) || name->find('/') != std::string::npos || !in_range(size, 0, INT64_MAX) ||
        !mtime) {
      return std::nullopt;
    }
    list_entry e;
    e.name = *name;
    e.size = static_cast<std::uint64_t>(*size);
    e.mtime = *mtime;
    e.dir = doc->boolean("d").value_or(false);
    out.push_back(std::move(e));
    lines.remove_prefix(nl + 1);
  }
  return out;
}

std::string pair_json(std::string_view code, std::string_view name) { return pair_json(code, name, {}); }

std::string pair_json(std::string_view code, std::string_view name, std::string_view kind) {
  json::writer w;
  w.begin_object().key("code").string(code).key("name").string(clean_name(std::string(name)));
  if (!kind.empty()) w.key("kind").string(kind);
  w.end_object();
  return w.take();
}

std::optional<pair_msg> parse_pair(std::string_view text) {
  if (text.size() > kMaxRequestBytes) return std::nullopt;
  const auto doc = json::parse(text, 4);
  const std::string* code = doc ? doc->str("code") : nullptr;
  if (!code || code->size() != kPairCodeChars) return std::nullopt;
  pair_msg out;
  out.code = *code;
  if (const std::string* name = doc->str("name")) out.name = clean_name(*name);
  if (const std::string* kind = doc->str("kind"); kind && *kind == kDeviceDesktop) out.kind = *kind;
  return out;
}

std::vector<std::uint8_t> encode_admin(std::uint32_t id, std::string_view text) {
  std::vector<std::uint8_t> out(4 + text.size());
  put_u32(out.data(), id);
  std::memcpy(out.data() + 4, text.data(), text.size());
  return out;
}

std::optional<admin_msg> parse_admin(std::span<const std::uint8_t> body) noexcept {
  if (body.size() < 4 || body.size() > 4 + kMaxRequestBytes) return std::nullopt;
  admin_msg m;
  m.id = get_u32(body.data());
  if (m.id == 0) return std::nullopt;
  m.json = std::string_view(reinterpret_cast<const char*>(body.data()) + 4, body.size() - 4);
  return m;
}

result<config> parse_config(std::string_view text, bool any_port, bool no_roots) {
  if (text.size() > kMaxConfigBytes) return err(status::invalid_arg);
  const auto doc = json::parse(text, 6);
  if (!doc) return err(status::corrupt);
  config c;
  const auto port = doc->integer("port");
  if (!in_range(port, any_port ? 0 : 1, 65535)) return err(status::invalid_arg);
  c.port = static_cast<std::uint16_t>(*port);
  const std::string* name = doc->str("name");
  c.name = name ? clean_name(*name) : std::string("MediaViewer");
  const json::value* roots = doc->find("roots");
  if (!roots || roots->k != json::kind::array || (roots->a.empty() && !no_roots) || roots->a.size() > kMaxRoots) {
    return err(status::invalid_arg);
  }
  std::set<std::string> seen;
  for (const auto& v : roots->a) {
    const std::string* id = v.str("id");
    const std::string* label = v.str("label");
    const std::string* path = v.str("path");
    if (!id || !valid_id(*id) || !seen.insert(*id).second || !label || label->size() > kMaxLabelBytes || !path ||
        path->empty()) {
      return err(status::invalid_arg);
    }
    // An absolute path: POSIX's, or a Windows drive's.
    const bool posix = path->front() == '/';
    const bool drive = path->size() > 2 && (*path)[1] == ':' && ((*path)[2] == '\\' || (*path)[2] == '/');
    if (!posix && !drive) return err(status::invalid_arg);
    root_config rc{*id, *label, *path};
    if (const json::value* b = v.find("backup")) {
      if (b->k != json::kind::object) return err(status::invalid_arg);
      const auto limit = b->integer("limit");
      const auto reserve = b->integer("reserve");
      if (!in_range(limit, 0, INT64_MAX) || (b->find("reserve") && !in_range(reserve, 0, INT64_MAX))) {
        return err(status::invalid_arg);
      }
      rc.backup = true;
      rc.limit = static_cast<std::uint64_t>(*limit);
      rc.reserve = reserve ? static_cast<std::uint64_t>(*reserve) : kDefaultReserve;
    }
    if (const json::value* m = v.find("mount")) {
      if (m->k != json::kind::boolean) return err(status::invalid_arg);
      rc.mount = v.boolean("mount").value_or(false);
    }
    if (v.find("volume")) {
      const std::string* g = v.str("volume");
      if (!g || g->size() > 64 || g->rfind("\\\\?\\Volume{", 0) != 0) return err(status::invalid_arg);
      rc.volume = *g;
    }
    c.roots.push_back(std::move(rc));
  }
  for (auto [k, into] : {std::pair{"relay", &c.relay}, std::pair{"local", &c.local}, std::pair{"public", &c.public_name}}) {
    if (const std::string* v = doc->str(k)) {
      if (v->size() > 300) return err(status::invalid_arg);  // as serve.json always allowed; caps carry <= kMaxAddressBytes
      *into = *v;
    }
  }
  if (doc->find("vpn_port")) {
    const auto p = doc->integer("vpn_port");
    if (!p || *p < 0 || *p > 65535) return err(status::invalid_arg);
    c.vpn_port = static_cast<std::uint16_t>(*p);
  }
  if (const json::value* l = doc->find("phone_lock")) {
    if (l->k != json::kind::boolean) return err(status::invalid_arg);
    c.phone_lock = doc->boolean("phone_lock").value_or(false);
  }
  if (const json::value* p = doc->find("phone_lock_pin")) {
    auto v = lock_pin::parse_value(*p);
    if (!v) return err(status::invalid_arg);
    if (c.phone_lock) c.phone_lock_pin = *v;  // never a PIN with the lock off
  }
  if (doc->find("trash_days")) {
    const auto d = doc->integer("trash_days");
    if (!d || *d < 0 || *d > 3650) return err(status::invalid_arg);
    c.trash_days = *d;
  }
  return c;
}

std::string config_json(const config& c) {
  json::writer w;
  w.begin_object().key("port").integer(c.port).key("name").string(c.name).key("roots").begin_array();
  for (const auto& r : c.roots) {
    w.begin_object().key("id").string(r.id).key("label").string(r.label).key("path").string(r.path);
    if (r.backup) {
      w.key("backup").begin_object();
      w.key("limit").integer(static_cast<std::int64_t>(r.limit));
      w.key("reserve").integer(static_cast<std::int64_t>(r.reserve));
      w.end_object();
    }
    if (r.mount) w.key("mount").boolean(true);
    if (!r.volume.empty()) w.key("volume").string(r.volume);
    w.end_object();
  }
  w.end_array();
  if (!c.relay.empty()) w.key("relay").string(c.relay);
  if (!c.local.empty()) w.key("local").string(c.local);
  if (!c.public_name.empty()) w.key("public").string(c.public_name);
  if (c.vpn_port != 0) w.key("vpn_port").integer(c.vpn_port);
  if (c.phone_lock) w.key("phone_lock").boolean(true);
  if (c.phone_lock && c.phone_lock_pin) w.key("phone_lock_pin").raw(lock_pin::to_json(*c.phone_lock_pin));
  if (c.trash_days != 0) w.key("trash_days").integer(c.trash_days);
  w.end_object();
  return w.take();
}

std::string device_folder_id(const std::array<std::uint8_t, 32>& device_public) {
  std::array<std::uint8_t, 32> h{};
  crypto_generichash(h.data(), h.size(), device_public.data(), device_public.size(), nullptr, 0);
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(16, '0');
  for (std::size_t i = 0; i < 8; ++i) {
    out[2 * i] = kHex[h[i] >> 4];
    out[2 * i + 1] = kHex[h[i] & 15];
  }
  return out;
}

std::string candidates_json(const std::vector<candidate>& c, std::string_view what) {
  json::writer w;
  w.begin_object();
  if (!what.empty()) w.key("do").string(std::string(what));
  w.key("candidates").begin_array();
  for (std::size_t i = 0; i < c.size() && i < kMaxCandidates; ++i) {
    w.begin_object().key("a").string(c[i].address).key("p").integer(c[i].port).end_object();
  }
  w.end_array().end_object();
  return w.take();
}

std::vector<candidate> parse_candidates(std::string_view text) {
  std::vector<candidate> out;
  const auto doc = json::parse(text, 4);
  if (!doc) return out;
  const json::value* a = doc->find("candidates");
  if (!a || a->k != json::kind::array) return out;
  for (const auto& v : a->a) {
    if (out.size() >= kMaxCandidates) break;
    if (v.k != json::kind::object) continue;
    const std::string* addr = v.str("a");
    const auto port = v.integer("p");
    if (!addr || addr->size() > 64 || !net::parse_address(*addr) || !in_range(port, 1, 65535)) continue;
    out.push_back({*addr, static_cast<std::uint16_t>(*port)});
  }
  return out;
}

// A candidate worth a SYN: a unicast address of somewhere, never this machine's
// loopback, an unspecified, multicast, broadcast or link-local one (a paired
// phone must not be able to make the NAS connect to its own services).
bool usable_candidate(const candidate& c, bool loopback_only) {
  const auto a = net::parse_address(c.address);
  if (!a || c.port == 0) return false;
  const auto& b = a->bytes;
  if (loopback_only) return !a->v6 && b[0] == 127;
  if (!a->v6) {
    if (b[0] == 0 || b[0] == 127 || b[0] >= 224) return false;     // unspecified, loopback, multicast, reserved, broadcast
    if (b[0] == 169 && b[1] == 254) return false;                  // link-local
    return true;
  }
  static constexpr std::array<std::uint8_t, 16> kZero{}, kOne{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  if (b == kZero || b == kOne) return false;                       // unspecified, loopback
  if (b[0] == 0xff) return false;                                  // multicast
  if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return false;         // link-local
  return true;
}

bool parse_relay_address(std::string_view address, std::string& host, std::uint16_t& port) {
  if (address.empty() || address.size() > 255) return false;  // the phone's limit for an address too
  for (const char ch : address) {
    if (static_cast<unsigned char>(ch) <= 0x20 || ch == 0x7f) return false;
  }
  const auto colon = address.find_last_of(':');
  if (colon == std::string_view::npos || colon == 0 || colon + 1 >= address.size() || address.size() - colon - 1 > 5) return false;
  std::string_view h = address.substr(0, colon);
  if (h.front() == '[') {
    if (h.size() < 3 || h.back() != ']') return false;
    h = h.substr(1, h.size() - 2);
  } else if (h.find(':') != std::string_view::npos) {
    return false;  // an IPv6 address needs its brackets
  }
  unsigned long p = 0;
  for (const char ch : address.substr(colon + 1)) {
    if (ch < '0' || ch > '9') return false;
    p = p * 10 + static_cast<unsigned long>(ch - '0');
  }
  if (p == 0 || p > 65535) return false;
  host.assign(h);
  port = static_cast<std::uint16_t>(p);
  return true;
}

std::string relay_connect_code(std::string_view relay_line, bool tls) {
  return std::string(tls ? kRelayTlsCodePrefix : kRelayCodePrefix) + std::string(relay_line);
}

std::optional<std::string> parse_relay_connect_code(std::string_view text, bool* tls) {
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!text.empty() && space(text.front())) text.remove_prefix(1);
  while (!text.empty() && space(text.back())) text.remove_suffix(1);
  // The scheme in any case, as a link may arrive.
  const auto starts = [&](std::string_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
      const char a = text[i] >= 'A' && text[i] <= 'Z' ? static_cast<char>(text[i] - 'A' + 'a') : text[i];
      if (a != prefix[i]) return false;
    }
    return true;
  };
  bool look = false;
  if (starts(kRelayTlsCodePrefix)) {
    text.remove_prefix(kRelayTlsCodePrefix.size());
    look = true;
  } else if (starts(kRelayCodePrefix)) {
    text.remove_prefix(kRelayCodePrefix.size());
  }
  if (tls) *tls = false;
  const std::size_t hash = text.find('#');
  if (hash == std::string_view::npos || text.find('#', hash + 1) != std::string_view::npos) return std::nullopt;
  const std::string_view key = text.substr(hash + 1);
  if (key.size() < 16 || key.size() > 4096) return std::nullopt;  // relay::kMinKeyChars, set_relay's cap
  for (const char ch : key) {
    if (static_cast<unsigned char>(ch) <= 0x20 || ch == 0x7f) return std::nullopt;
  }
  std::string host;
  std::uint16_t port = 0;
  if (!parse_relay_address(text.substr(0, hash), host, port)) return std::nullopt;
  if (tls) *tls = look;
  return std::string(text);
}

std::array<std::uint8_t, 16> relay_token(const std::array<std::uint8_t, 32>& access_key,
                                         const std::array<std::uint8_t, 32>& device_public) {
  static const unsigned char label[] = "MediaViewer relay token v1";
  std::array<unsigned char, sizeof label - 1 + 32> m{};
  std::memcpy(m.data(), label, sizeof label - 1);
  std::memcpy(m.data() + sizeof label - 1, device_public.data(), 32);
  std::array<std::uint8_t, 16> out{};
  crypto_generichash(out.data(), out.size(), m.data(), m.size(), access_key.data(), access_key.size());
  return out;
}

std::string convert_plan_json(const convert_plan& p) {
  json::writer w;
  w.begin_object()
      .key("duration_ms").integer(p.duration_ms)
      .key("segment_ms").integer(p.segment_ms)
      .key("segments").integer(p.segments)
      .key("width").integer(p.width)
      .key("height").integer(p.height)
      .end_object();
  return w.take();
}

std::optional<convert_plan> parse_convert_plan(std::string_view text) {
  if (text.size() > kMaxRequestBytes) return std::nullopt;
  const auto doc = json::parse(text, 2);
  if (!doc || doc->k != json::kind::object) return std::nullopt;
  const auto d = doc->integer("duration_ms"), s = doc->integer("segment_ms"), n = doc->integer("segments");
  const auto w = doc->integer("width"), h = doc->integer("height");
  if (!in_range(d, 1, std::int64_t{1} << 40) || !in_range(s, 500, 60000) || !in_range(n, 1, kMaxConvertSegments) ||
      !in_range(w, 1, 16384) || !in_range(h, 1, 16384)) {
    return std::nullopt;
  }
  // The segments cover the duration; a short tail may join the segment before it.
  const std::int64_t whole = (*d + *s - 1) / *s;
  if (*n != whole && *n != whole - 1) return std::nullopt;
  convert_plan p;
  p.duration_ms = *d;
  p.segment_ms = static_cast<std::uint32_t>(*s);
  p.segments = static_cast<std::uint32_t>(*n);
  p.width = static_cast<std::uint32_t>(*w);
  p.height = static_cast<std::uint32_t>(*h);
  return p;
}

}  // namespace mv::driftwire::serve
