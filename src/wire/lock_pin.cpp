// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "wire/lock_pin.h"

#include <sodium.h>

#include <algorithm>

#include "core/json.h"

namespace mv::driftwire::lock_pin {

namespace {

// Bound into the hash, so a verifier made for anything else never checks as a lock PIN.
constexpr char kLabel[] = "mv.lock_pin.v1:";

template <std::size_t N>
std::string hex(const std::array<std::uint8_t, N>& b) {
  std::string out(N * 2, '0');
  sodium_bin2hex(out.data(), out.size() + 1, b.data(), b.size());
  return out;
}

template <std::size_t N>
std::optional<std::array<std::uint8_t, N>> unhex(const std::string* s) {
  if (!s || s->size() != N * 2) return std::nullopt;
  std::array<std::uint8_t, N> out{};
  std::size_t len = 0;
  if (sodium_hex2bin(out.data(), out.size(), s->data(), s->size(), nullptr, &len, nullptr) != 0 || len != N) {
    return std::nullopt;
  }
  return out;
}

std::optional<hash_t> stretch(std::string_view pin, const salt_t& salt, std::uint64_t ops, std::uint64_t mem) {
  if (!well_formed(pin) || !sane_cost(ops, mem)) return std::nullopt;
  if (sodium_init() < 0) return std::nullopt;
  std::array<char, sizeof kLabel - 1 + kDigits> input{};
  std::copy_n(kLabel, sizeof kLabel - 1, input.begin());
  std::copy(pin.begin(), pin.end(), input.begin() + (sizeof kLabel - 1));
  hash_t out{};
  const int rc = crypto_pwhash(out.data(), out.size(), input.data(), input.size(), salt.data(), ops,
                               static_cast<std::size_t>(mem), crypto_pwhash_ALG_ARGON2ID13);
  sodium_memzero(input.data(), input.size());
  if (rc != 0) return std::nullopt;  // out of memory
  return out;
}

}  // namespace

bool well_formed(std::string_view pin) noexcept {
  return pin.size() == kDigits && std::all_of(pin.begin(), pin.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool sane_cost(std::uint64_t ops, std::uint64_t mem) noexcept {
  return ops >= kMinOps && ops <= kMaxOps && mem >= kMinMem && mem <= kMaxMem;
}

std::optional<verifier> make_with_salt(std::string_view pin, const salt_t& salt, std::uint64_t ops, std::uint64_t mem) {
  const auto h = stretch(pin, salt, ops, mem);
  if (!h) return std::nullopt;
  verifier v;
  v.salt = salt;
  v.ops = ops;
  v.mem = mem;
  v.hash = *h;
  return v;
}

std::optional<verifier> make(std::string_view pin, std::uint64_t ops, std::uint64_t mem) {
  if (sodium_init() < 0) return std::nullopt;
  salt_t salt{};
  randombytes_buf(salt.data(), salt.size());
  return make_with_salt(pin, salt, ops, mem);
}

bool check(const verifier& v, std::string_view pin) {
  const auto h = stretch(pin, v.salt, v.ops, v.mem);
  return h && sodium_memcmp(h->data(), v.hash.data(), kHashBytes) == 0;
}

std::string to_json(const verifier& v) {
  json::writer w;
  w.begin_object()
      .key("salt").string(hex(v.salt))
      .key("ops").integer(static_cast<std::int64_t>(v.ops))
      .key("mem").integer(static_cast<std::int64_t>(v.mem))
      .key("hash").string(hex(v.hash))
      .end_object();
  return w.take();
}

std::optional<verifier> parse(std::string_view text) {
  if (text.size() > kMaxJsonBytes) return std::nullopt;
  const auto doc = json::parse(text, 2);
  if (!doc) return std::nullopt;
  return parse_value(*doc);
}

std::optional<verifier> parse_value(const json::value& doc) {
  if (doc.k != json::kind::object) return std::nullopt;
  const auto ops = doc.integer("ops");
  const auto mem = doc.integer("mem");
  const auto salt = unhex<kSaltBytes>(doc.str("salt"));
  const auto hash = unhex<kHashBytes>(doc.str("hash"));
  if (!ops || !mem || *ops <= 0 || *mem <= 0 || !salt || !hash) return std::nullopt;
  verifier v;
  v.ops = static_cast<std::uint64_t>(*ops);
  v.mem = static_cast<std::uint64_t>(*mem);
  if (!sane_cost(v.ops, v.mem)) return std::nullopt;
  v.salt = *salt;
  v.hash = *hash;
  return v;
}

}  // namespace mv::driftwire::lock_pin
