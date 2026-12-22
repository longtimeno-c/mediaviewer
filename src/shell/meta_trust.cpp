// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/meta_trust.h"

namespace mv::shell {

meta_trust run_meta_trust(const std::string& path, const meta::metadata& m) noexcept {
  meta_trust t;
  try {
    t.path = path;
    t.privacy = meta::privacy_scan(path, m);
  } catch (...) {
    t.privacy.clear();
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
