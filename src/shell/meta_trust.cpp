// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/meta_trust.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>

#include "io/file.h"
#include "io/file_port.h"
#include "io/signature_check.h"
#include "meta/c2pa_verify.h"

namespace mv::shell {
namespace {

// Hashing means reading the whole file: past this the pane says so instead.
constexpr std::uint64_t kMaxCheckedFile = 256ull << 20;

constexpr const char* kTimeNotChecked = " (time not checked)";

std::int64_t utc_now() {
  using namespace std::chrono;
  const auto now = floor<seconds>(system_clock::now());
  const auto day = floor<days>(now);
  const year_month_day d(day);
  const hh_mm_ss t(now - day);
  return ((static_cast<std::int64_t>(static_cast<int>(d.year())) * 100 + static_cast<unsigned>(d.month())) * 100 +
          static_cast<unsigned>(d.day())) * 1000000 +
         t.hours().count() * 10000 + t.minutes().count() * 100 + t.seconds().count();
}

// #605. Only JPEG and PNG can be checked (meta/c2pa_verify.h); any other file
// keeps the reader's own "Not checked" row and is not read again.
std::shared_ptr<const meta::metadata> check_credentials(const std::string& path, const meta::metadata& m,
                                                         const std::function<bool()>& superseded) {
  const auto is_validation = [](const meta::property& p) { return p.raw_tag == "C2PA.validation"; };
  if (!m.s.credentials.empty() || std::none_of(m.properties.begin(), m.properties.end(), is_validation)) return nullptr;
  auto head = io::read_prefix(path, 8);
  if (!head || head->size() < 4) return nullptr;
  const bool jpeg = (*head)[0] == 0xFF && (*head)[1] == 0xD8, png = (*head)[0] == 0x89 && (*head)[1] == 'P';
  if (!jpeg && !png) return nullptr;
  const auto before = io::stat_path(path);
  if (!before || before->size != m.s.file_size) return nullptr;  // not the file the record describes
  meta::c2pa::verdict v;
  v.what = meta::c2pa::outcome::unchecked;
  if (m.s.file_size > kMaxCheckedFile) {
    v.reason = "the file is too large";
  } else if (auto file = io::read_all(path)) {
    v = meta::c2pa::verify_credentials(*file, {.check = &io::check_signature,
                                               .anchors = meta::c2pa::trust_anchors(),
                                               .signers = meta::c2pa::trusted_signers(),
                                               .now = utc_now(),
                                               .stop = superseded});
    const auto after = io::stat_path(path);
    if (superseded() || !after || after->size != before->size || after->mtime_ns != before->mtime_ns) return nullptr;
  } else {
    return nullptr;  // unreadable now, perhaps not next time
  }
  const std::string line = meta::c2pa::describe(v);
  if (line.empty()) return nullptr;
  auto out = std::make_shared<meta::metadata>(m);
  out->s.credentials = line;
  for (meta::property& p : out->properties) {
    if (is_validation(p)) p.value = p.raw = line;
    // Outside the signature, and its own is not verified: anyone can rewrite it.
    if (p.raw_tag == "C2PA.signature.time") p.value += kTimeNotChecked;
  }
  if (!out->s.c2pa_signed.empty()) out->s.c2pa_signed += kTimeNotChecked;
  return out;
}

}  // namespace

meta_trust run_meta_trust(const std::string& path, const meta::metadata& m) noexcept {
  // One item is on screen at a time: a newer pass makes this one's hashing moot.
  static std::atomic<std::uint64_t> latest{0};
  const std::uint64_t mine = ++latest;
  meta_trust t;
  try {
    t.path = path;
    t.privacy = meta::privacy_scan(path, m);
  } catch (...) {
    t.privacy.clear();
  }
  try {
    t.checked = check_credentials(path, m, [mine] { return latest.load() != mine; });
  } catch (...) {
    t.checked.reset();
  }
  return t;
}

meta::write_fields privacy_remove_fields(const meta::metadata& m, std::span<const meta::privacy_finding> findings,
                                         int kind) {
  std::vector<meta::privacy_finding> chosen;
  for (const meta::privacy_finding& f : findings) {
    if (f.removable && (kind < 0 || static_cast<int>(f.kind) == kind)) chosen.push_back(f);
  }
  return meta::privacy_removal(m, chosen);
}

std::string private_copy_error(status s) {
  switch (s) {
    case status::invalid_arg: return "Nothing here can be left out of a copy";
    case status::unsupported_format: return "A copy without these can't be made of this kind of file";
    case status::corrupt: return "The file's metadata is too damaged to copy safely";
    case status::internal: return "The copy still held what it should leave out, so it was not kept";
    default: return "Couldn't save the copy";
  }
}

}  // namespace mv::shell
