// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The library's lock PIN (docs/plans/mobile.md §12): six digits the owner chooses on the host
// with "Phones must lock MediaViewer". A phone that cannot use Face ID, and an Apple TV, open the
// library with it.
//
// The PIN never travels or rests in the clear. The owner's desktop stretches it with Argon2id
// under a fresh salt and sends the service only the result, the verifier; the service keeps it
// in serve.json and hands it to every paired device in its caps (kCapsLockPin) beside "lock".
// A device checks a typed PIN against it on its own and keeps nothing else. Six digits are a
// million guesses: the cost makes each one slow, and each device counts its own wrong tries.
// Portable (D9); no I/O.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mv::json {
struct value;
}

namespace mv::driftwire::lock_pin {

inline constexpr std::size_t kDigits = 6;
inline constexpr std::size_t kSaltBytes = 16;
inline constexpr std::size_t kHashBytes = 32;

// The cost every new verifier gets: 128 MiB and 3 passes, about half a second on a phone or an
// Apple TV, so a wrong try is slow everywhere and a copied verifier costs real work to search.
inline constexpr std::uint64_t kOps = 3;
inline constexpr std::uint64_t kMem = 128ull * 1024 * 1024;
// What a verifier may ask of a device, at most and at least, so a tampered one can neither make
// a phone spend a gigabyte nor be cheap enough to mean nothing.
inline constexpr std::uint64_t kMinOps = 2, kMaxOps = 6;
inline constexpr std::uint64_t kMinMem = 32ull * 1024 * 1024, kMaxMem = 256ull * 1024 * 1024;
// The longest verifier as JSON, with room to spare.
inline constexpr std::size_t kMaxJsonBytes = 256;

using salt_t = std::array<std::uint8_t, kSaltBytes>;
using hash_t = std::array<std::uint8_t, kHashBytes>;

struct verifier {
  salt_t salt{};
  std::uint64_t ops = kOps;
  std::uint64_t mem = kMem;
  hash_t hash{};
  bool operator==(const verifier&) const = default;
};

// Exactly kDigits ASCII digits.
[[nodiscard]] bool well_formed(std::string_view pin) noexcept;
// A cost a device will pay: within kMin/kMax.
[[nodiscard]] bool sane_cost(std::uint64_t ops, std::uint64_t mem) noexcept;

// A new verifier with a fresh salt. nullopt: not well formed, or the memory could not be had.
[[nodiscard]] std::optional<verifier> make(std::string_view pin, std::uint64_t ops = kOps, std::uint64_t mem = kMem);
// The same with a given salt: the sample library's, whose demo PIN everyone knows anyway.
[[nodiscard]] std::optional<verifier> make_with_salt(std::string_view pin, const salt_t& salt, std::uint64_t ops = kOps,
                                                     std::uint64_t mem = kMem);
// Whether `pin` is the one `v` was made from, in constant time over the hash. False for a pin
// that is not well formed and for a cost that is not sane.
[[nodiscard]] bool check(const verifier& v, std::string_view pin);

// {"salt":hex,"ops":n,"mem":n,"hash":hex}. parse: nullopt for anything else, a cost that is not
// sane included.
[[nodiscard]] std::string to_json(const verifier& v);
[[nodiscard]] std::optional<verifier> parse(std::string_view json);
// The same from a value already parsed (the caps, serve.json).
[[nodiscard]] std::optional<verifier> parse_value(const json::value& v);

}  // namespace mv::driftwire::lock_pin
