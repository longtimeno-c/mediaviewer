// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #604 "What this file reveals" (privacy.h).
#include "meta/privacy.h"

#include <exiv2/exiv2.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include "codec/decode.h"
#include "io/collision_name.h"
#include "io/file.h"
#include "io/replace.h"
#include "meta/internal.h"
#include "meta/parse.h"
#include "meta/strip.h"

namespace mv::meta {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kValueChars = 120;
constexpr std::uint64_t kMaxInMemoryCopy = 1ull << 30;  // a still or RAW read whole; clips are patched
constexpr std::size_t kMaxThumbFile = 128u << 20;

bool starts(std::string_view s, std::string_view p) noexcept { return s.substr(0, p.size()) == p; }
bool ends(std::string_view s, std::string_view p) noexcept {
  return s.size() >= p.size() && s.substr(s.size() - p.size()) == p;
}
std::string lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
  return out;
}
bool blank(std::string_view s) noexcept {
  for (char c : s) {
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\0' && c != '?') return false;
  }
  return true;
}
bool any_of(std::string_view key, std::initializer_list<std::string_view> list) noexcept {
  return std::find(list.begin(), list.end(), key) != list.end();
}
bool any_prefix(std::string_view key, std::initializer_list<std::string_view> list) noexcept {
  for (std::string_view p : list) {
    if (starts(key, p)) return true;
  }
  return false;
}

// Exiv2's groups for EXIF's own IFDs; any other Exif.<group> is a maker note.
bool standard_exif_group(std::string_view g) noexcept {
  return g == "Image" || g == "Photo" || g == "GPSInfo" || g == "Iop" || g == "Thumbnail" || g == "MpfInfo" ||
         starts(g, "Image") || starts(g, "SubImage") || starts(g, "SubThumb") || g == "PanasonicRaw";
}
std::string_view exif_group(std::string_view key) noexcept {
  const std::size_t a = key.find('.');
  const std::size_t b = key.find('.', a + 1);
  if (a == std::string_view::npos || b == std::string_view::npos) return {};
  return key.substr(a + 1, b - a - 1);
}
std::string_view last_name(std::string_view key) noexcept {
  const std::size_t dot = key.rfind('.');
  return dot == std::string_view::npos ? key : key.substr(dot + 1);
}

// The first character after the key's root property: "Xmp.xmpMM.History[1]/…"
// -> "Xmp.xmpMM.History".
std::string xmp_root(std::string_view key) {
  const std::size_t cut = key.find_first_of("[/");
  return std::string(cut == std::string_view::npos ? key : key.substr(0, cut));
}

std::string one_line(std::string_view v) {
  std::string out = parse::clean_text(v, kValueChars);
  for (char& c : out) {
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
  }
  return out;
}

const char* source_of(const property& p) {
  switch (p.space) {
    case origin::exif: return standard_exif_group(exif_group(p.raw_tag)) ? "EXIF" : "maker note";
    case origin::iptc: return "IPTC";
    case origin::xmp:
      return p.group.find("(sidecar)") != std::string::npos ? "XMP sidecar" : "XMP";
    case origin::xmp_raw: return "XMP";
    case origin::container: return "clip tags";
    case origin::c2pa: return "Content Credentials";
    case origin::png_text: return "PNG text";
    case origin::icc: return "ICC profile";
    case origin::computed: return "computed";
  }
  return "";
}

const char* title_of(privacy_kind k) {
  switch (k) {
    case privacy_kind::location: return "Where it was taken";
    case privacy_kind::route: return "GPS track";
    case privacy_kind::place_names: return "Place names";
    case privacy_kind::owner: return "Camera owner";
    case privacy_kind::creator: return "Creator";
    case privacy_kind::copyright: return "Copyright";
    case privacy_kind::camera_serial: return "Camera serial number";
    case privacy_kind::lens_serial: return "Lens serial number";
    case privacy_kind::maker_note: return "Identifiers in the maker note";
    case privacy_kind::file_paths: return "Folders on a computer";
    case privacy_kind::edit_history: return "Edit history";
    case privacy_kind::ai_prompt: return "AI prompt and settings";
    case privacy_kind::c2pa_signer: return "Content Credentials signer";
    case privacy_kind::thumbnail: return "Hidden thumbnail";
  }
  return "";
}

bool is_location_key(const property& p) {
  const std::string_view k = p.raw_tag;
  if (starts(k, "Exif.GPSInfo.") || starts(k, "Xmp.exif.GPS")) return true;
  if (p.space == origin::container) {
    const std::string l = lower(k);
    return l.find("location") != std::string::npos || ends(l, ".\xc2\xa9xyz") || ends(l, ".xyz");
  }
  return false;
}

bool is_place_key(std::string_view k) {
  return any_of(k, {"Iptc.Application2.City", "Iptc.Application2.SubLocation", "Iptc.Application2.ProvinceState",
                    "Iptc.Application2.CountryName", "Iptc.Application2.CountryCode", "Xmp.photoshop.City",
                    "Xmp.photoshop.State", "Xmp.photoshop.Country", "Xmp.iptc.Location", "Xmp.iptc.CountryCode"}) ||
         any_prefix(k, {"Xmp.iptcExt.LocationCreated", "Xmp.iptcExt.LocationShown"});
}

bool is_history_key(std::string_view k) {
  return any_prefix(k, {"Xmp.xmpMM.History", "Xmp.xmpMM.DerivedFrom", "Xmp.xmpMM.Ingredients", "Xmp.xmpMM.Pantry",
                        "Xmp.xmpMM.Manifest", "Xmp.photoshop.DocumentAncestors", "Xmp.photoshop.History",
                        "Xmp.crs.RawFileName"});
}

bool is_prompt(const property& p) {
  if (p.space == origin::png_text) {
    const std::string kw = lower(last_name(p.raw_tag));
    if (any_of(kw, {"parameters", "prompt", "workflow", "negative_prompt", "sd-metadata", "invokeai_metadata",
                    "dream", "generation_data"})) {
      return true;
    }
    if (kw == "comment" && p.raw.find("\"prompt\"") != std::string::npos) return true;  // NovelAI's JSON
  }
  if (any_of(p.raw_tag, {"Exif.Photo.UserComment", "Exif.Image.ImageDescription", "Xmp.exif.UserComment",
                         "Xmp.dc.description", "Xmp.tiff.ImageDescription"}) ||
      p.space == origin::png_text) {
    return looks_like_generation_parameters(p.raw.empty() ? p.value : p.raw);
  }
  return false;
}

// The kind (if any) a row is, apart from file paths, which any row can hold.
std::optional<privacy_kind> kind_of(const property& p) {
  const std::string_view k = p.raw_tag;
  if (is_location_key(p)) return privacy_kind::location;
  if (is_place_key(k)) return privacy_kind::place_names;
  if (any_of(k, {"Exif.Photo.CameraOwnerName", "Xmp.exifEX.CameraOwnerName", "Xmp.aux.OwnerName"})) {
    return privacy_kind::owner;
  }
  if (any_of(k, {"Exif.Image.Artist", "Exif.Image.XPAuthor", "Xmp.dc.creator", "Xmp.tiff.Artist",
                 "Iptc.Application2.Byline", "Iptc.Application2.Writer", "Iptc.Application2.Contact",
                 "Xmp.photoshop.CaptionWriter"}) ||
      starts(k, "Xmp.iptc.CreatorContactInfo")) {
    return privacy_kind::creator;
  }
  if (any_of(k, {"Exif.Image.Copyright", "Xmp.dc.rights", "Xmp.tiff.Copyright", "Iptc.Application2.Copyright"}) ||
      starts(k, "Xmp.xmpRights.")) {
    return privacy_kind::copyright;
  }
  if (p.space == origin::container) {
    const std::string l = lower(last_name(k));
    if (l == "author" || l == "artist" || l == "\xc2\xa9""aut" || l == "\xc2\xa9""art") return privacy_kind::creator;
    if (l == "copyright" || l == "\xc2\xa9""cpy") return privacy_kind::copyright;
  }
  if (any_of(k, {"Exif.Photo.BodySerialNumber", "Exif.Image.CameraSerialNumber", "Xmp.aux.SerialNumber",
                 "Xmp.exifEX.BodySerialNumber"})) {
    return privacy_kind::camera_serial;
  }
  if (any_of(k, {"Exif.Photo.LensSerialNumber", "Xmp.aux.LensSerialNumber", "Xmp.exifEX.LensSerialNumber"})) {
    return privacy_kind::lens_serial;
  }
  if (p.space == origin::exif && !standard_exif_group(exif_group(k))) {
    const std::string n = lower(last_name(k));
    if (n.find("serial") != std::string::npos || n.find("ownername") != std::string::npos) {
      return privacy_kind::maker_note;
    }
  }
  if (is_history_key(k)) return privacy_kind::edit_history;
  if (is_prompt(p)) return privacy_kind::ai_prompt;
  if (k == "C2PA.signature.subject") return privacy_kind::c2pa_signer;
  return std::nullopt;
}

// ---- What a copy can do ------------------------------------------------------

enum class action : std::uint8_t { gps, ifd_tag, maker_note, iptc, xmp, png_text, c2pa, clip_location, clip_people, none };

action action_of(const property& p, privacy_kind kind) {
  const std::string_view k = p.raw_tag;
  switch (p.space) {
    case origin::exif: {
      if (starts(k, "Exif.GPSInfo.")) return action::gps;
      const std::string_view g = exif_group(k);
      if (g == "Image" || g == "Photo") return action::ifd_tag;
      return standard_exif_group(g) ? action::none : action::maker_note;
    }
    case origin::iptc: return action::iptc;
    case origin::xmp: return action::xmp;
    case origin::png_text: return action::png_text;
    case origin::c2pa: return action::c2pa;
    case origin::container:
      if (kind == privacy_kind::location) return action::clip_location;
      if (kind == privacy_kind::creator || kind == privacy_kind::copyright) return action::clip_people;
      return action::none;
    default: return action::none;
  }
}

bool supports(copy_container c, action a) {
  using cc = copy_container;
  switch (a) {
    case action::gps: case action::ifd_tag:
      return c == cc::jpeg || c == cc::png || c == cc::tiff || c == cc::heif || c == cc::cr3;
    case action::maker_note: return c == cc::jpeg || c == cc::png || c == cc::heif;
    case action::iptc: return c == cc::jpeg;
    case action::xmp: return c != cc::none;
    case action::png_text: return c == cc::png;
    case action::c2pa: return c == cc::jpeg || c == cc::png || c == cc::heif || c == cc::cr3 || c == cc::clip;
    case action::clip_location: case action::clip_people: return c == cc::clip;
    case action::none: return false;
  }
  return false;
}

std::string edit_history_value(const std::vector<const property*>& rows) {
  std::set<std::string> steps;
  std::string agent;
  for (const property* p : rows) {
    const std::string_view k = p->raw_tag;
    if (starts(k, "Xmp.xmpMM.History[")) steps.insert(std::string(k.substr(0, k.find(']') + 1)));
    if (agent.empty() && ends(k, "stEvt:softwareAgent") && !blank(p->value)) agent = p->value;
  }
  std::string out;
  if (!steps.empty()) out = std::to_string(steps.size()) + (steps.size() == 1 ? " step" : " steps");
  if (!agent.empty()) out += (out.empty() ? "" : ", ") + agent;
  if (out.empty() && !rows.empty()) out = rows.front()->value;
  return one_line(out);
}

}  // namespace

// ---- Pure helpers ------------------------------------------------------------

bool looks_like_path(std::string_view t) noexcept {
  for (std::size_t i = 0; i < t.size(); ++i) {
    const std::string_view s = t.substr(i);
    if (starts(s, "/Users/") || starts(s, "/home/") || starts(s, "/Volumes/") || starts(s, "/private/") ||
        starts(s, "file:///") || starts(s, "\\\\") || starts(s, "/mnt/") || starts(s, "/media/")) {
      return i == 0 || t[i - 1] == ' ' || t[i - 1] == '"' || t[i - 1] == '\'' || t[i - 1] == '(' || t[i - 1] == '=' ||
             t[i - 1] == ':' || t[i - 1] == '>';
    }
    if (s.size() >= 3 && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')) && s[1] == ':' &&
        s[2] == '\\' && (i == 0 || t[i - 1] == ' ' || t[i - 1] == '"' || t[i - 1] == '\'' || t[i - 1] == '>')) {
      return true;
    }
  }
  return false;
}

bool looks_like_generation_parameters(std::string_view t) noexcept {
  const bool steps = t.find("Steps: ") != std::string_view::npos;
  const bool other = t.find("Sampler: ") != std::string_view::npos || t.find("Seed: ") != std::string_view::npos ||
                     t.find("CFG scale: ") != std::string_view::npos;
  return (steps && other) || t.find("Negative prompt: ") != std::string_view::npos;
}

std::string private_copy_name(std::string_view file_name) {
  std::size_t dot = file_name.rfind('.');
  if (dot == std::string_view::npos || dot == 0) dot = file_name.size();
  return std::string(file_name.substr(0, dot)) + " (shareable)" + std::string(file_name.substr(dot));
}

copy_container sniff_container(std::span<const std::uint8_t> h) noexcept {
  if (h.size() >= 3 && h[0] == 0xFF && h[1] == 0xD8 && h[2] == 0xFF) return copy_container::jpeg;
  static constexpr std::uint8_t kPng[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (h.size() >= 8 && std::memcmp(h.data(), kPng, 8) == 0) return copy_container::png;
  if (h.size() >= 4 && ((h[0] == 'I' && h[1] == 'I') || (h[0] == 'M' && h[1] == 'M'))) {
    const bool le = h[0] == 'I';
    const unsigned magic = le ? (h[2] | h[3] << 8) : (h[2] << 8 | h[3]);
    if (magic == 42 || magic == 0x55 || magic == 0x4F52 || magic == 0x5352) return copy_container::tiff;
  }
  if (h.size() >= 12 && std::memcmp(h.data() + 4, "ftyp", 4) == 0) {
    const std::string_view brand(reinterpret_cast<const char*>(h.data() + 8), 4);
    if (brand == "crx ") return copy_container::cr3;
    if (brand == "heic" || brand == "heix" || brand == "heim" || brand == "heis" || brand == "mif1" ||
        brand == "msf1" || brand == "avif" || brand == "avis" || brand == "hevc" || brand == "hevx") {
      return copy_container::heif;
    }
    return copy_container::clip;
  }
  // QuickTime files that start with another box (wide, mdat, moov, free).
  if (h.size() >= 8 && (std::memcmp(h.data() + 4, "moov", 4) == 0 || std::memcmp(h.data() + 4, "wide", 4) == 0 ||
                        std::memcmp(h.data() + 4, "mdat", 4) == 0)) {
    return copy_container::clip;
  }
  return copy_container::none;
}

// ---- The findings --------------------------------------------------------------

std::vector<privacy_finding> privacy_findings(const metadata& m, copy_container c) {
  std::vector<std::vector<const property*>> rows(kPrivacyKinds);
  for (const property& p : m.properties) {
    if (blank(p.value) && blank(p.raw)) continue;
    if (const auto k = kind_of(p)) {
      // A lens or body with no serial writes zeros ("0000000000"): nothing told.
      const bool serial = *k == privacy_kind::camera_serial || *k == privacy_kind::lens_serial;
      const std::string& sv = p.value.empty() ? p.raw : p.value;
      if (!(serial && sv.find_first_not_of("0 ") == std::string::npos)) rows[static_cast<int>(*k)].push_back(&p);
    }
    if (p.space != origin::computed && p.space != origin::icc &&
        (looks_like_path(p.raw) || looks_like_path(p.value))) {
      auto& v = rows[static_cast<int>(privacy_kind::file_paths)];
      if (std::find(v.begin(), v.end(), &p) == v.end()) v.push_back(&p);
    }
  }
  const location_rights rights = location_rights_of(m);
  std::vector<privacy_finding> out;
  for (int i = 0; i < kPrivacyKinds; ++i) {
    const auto kind = static_cast<privacy_kind>(i);
    const auto& r = rows[static_cast<std::size_t>(i)];
    privacy_finding f;
    f.kind = kind;
    f.title = title_of(kind);
    if (kind == privacy_kind::route) {
      if (m.route.empty()) continue;
      f.value = m.route.size() == 1 ? std::string("A GPS fix in the clip's telemetry")
                                    : std::to_string(m.route.size()) + " positions in the clip's telemetry";
      f.source = "telemetry";
      out.push_back(std::move(f));  // only re-encoding without the track could drop it: neither offered
      continue;
    }
    if (r.empty()) {
      if (kind == privacy_kind::location && m.s.where) {
        // A position with no row behind it (none today); shown, never offered.
        f.value = m.s.gps;
        f.source = "file";
        out.push_back(std::move(f));
      }
      continue;
    }
    std::vector<std::string> sources;
    bool copy_ok = true, remove_ok = m.writes_in_file && kind != privacy_kind::c2pa_signer;
    bool any_gps = false;
    for (const property* p : r) {
      f.keys.push_back(p->raw_tag);
      const std::string s = source_of(*p);
      if (std::find(sources.begin(), sources.end(), s) == sources.end()) sources.push_back(s);
      const action a = action_of(*p, kind);
      if (!supports(c, a)) copy_ok = false;
      if (a == action::gps || (p->space == origin::xmp && starts(p->raw_tag, "Xmp.exif.GPS"))) {
        any_gps = true;
        continue;  // the Location row's remove takes these, all together
      }
      if (p->space != origin::exif && p->space != origin::iptc && p->space != origin::xmp) remove_ok = false;
      else if (access_of(p->raw_tag, write_target::in_file) != tag_access::editable) remove_ok = false;
    }
    if (any_gps && !rights.can_clear) remove_ok = false;
    if (f.keys.size() > kMaxTagEdits / 2) remove_ok = false;
    for (const std::string& s : sources) f.source += (f.source.empty() ? "" : ", ") + s;

    switch (kind) {
      case privacy_kind::location:
        f.value = !m.s.gps.empty() ? m.s.gps : one_line(r.front()->value);
        break;
      case privacy_kind::edit_history: f.value = edit_history_value(r); break;
      case privacy_kind::file_paths: {
        const property* p = r.front();
        const std::string& text = looks_like_path(p->raw) ? p->raw : p->value;
        f.value = one_line(text);
        break;
      }
      case privacy_kind::maker_note: {
        std::string v;
        for (const property* p : r) {
          v += (v.empty() ? "" : "; ") + (p->label.empty() ? p->name : p->label) + " " + p->value;
        }
        f.value = one_line(v);
        break;
      }
      default: f.value = one_line(r.front()->value.empty() ? r.front()->raw : r.front()->value); break;
    }
    f.removable = remove_ok;
    f.copy_drops = copy_ok;
    out.push_back(std::move(f));
  }
  return out;
}

write_fields privacy_removal(const metadata& m, std::span<const privacy_finding> which) {
  write_fields f;
  if (!m.writes_in_file) return f;
  std::set<std::string> seen;
  for (const privacy_finding& x : which) {
    if (!x.removable) continue;
    for (const std::string& k : x.keys) {
      if (starts(k, "Exif.GPSInfo.") || starts(k, "Xmp.exif.GPS")) {
        f.location = change<geo_point>::remove();
        continue;
      }
      if (seen.insert(k).second && f.tags.size() < kMaxTagEdits) f.tags.push_back({k, change<std::string>::remove()});
    }
  }
  return f;
}

std::string privacy_table(std::span<const privacy_finding> findings) {
  const auto field = [](std::string s) {
    for (char& c : s) {
      if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    }
    return s;
  };
  std::string out;
  for (const privacy_finding& f : findings) {
    out += std::to_string(static_cast<int>(f.kind));
    out += '\t' + field(f.title) + '\t' + field(f.value) + '\t' + field(f.source) + '\t';
    if (f.removable) out += 'r';
    if (f.copy_drops) out += 'c';
    out += '\n';
  }
  return out;
}

// ---- The thumbnail -------------------------------------------------------------

namespace {

struct grey {
  int w = 0, h = 0;
  std::vector<float> v;  // 0..255
};

grey to_grey(const codec::raster& r) {
  grey g;
  g.w = static_cast<int>(r.width);
  g.h = static_cast<int>(r.height);
  g.v.resize(static_cast<std::size_t>(g.w) * g.h);
  for (std::size_t i = 0; i < g.v.size(); ++i) {
    const std::uint8_t* p = r.rgba.data() + 4 * i;
    g.v[i] = 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2];
  }
  return g;
}

// Cameras pad a 3:2 picture's thumbnail to 160x120 with black bands. The
// picture's own shape, centred, is the candidate; it counts only when what it
// cuts away is flat black, so a dark scene's own edges are never taken for
// bars (a night shot's rows are dark too, but not flat).
bool bands_black(const grey& g, int x0, int y0, int x1, int y1) {
  double s = 0, ss = 0;
  std::size_t n = 0;
  for (int y = 0; y < g.h; ++y) {
    for (int x = 0; x < g.w; ++x) {
      if (x >= x0 && x < x1 && y >= y0 && y < y1) continue;
      const double v = g.v[static_cast<std::size_t>(y) * g.w + x];
      s += v;
      ss += v * v;
      ++n;
    }
  }
  if (n == 0) return true;
  const double mean = s / n;
  return mean < 16.0 && ss / n - mean * mean < 36.0;
}

std::vector<float> sample(const grey& g, int x0, int y0, int x1, int y1, int n) {
  std::vector<float> out(static_cast<std::size_t>(n) * n, 0.f);
  for (int j = 0; j < n; ++j) {
    for (int i = 0; i < n; ++i) {
      const int ax = x0 + (x1 - x0) * i / n, bx = std::max(ax + 1, x0 + (x1 - x0) * (i + 1) / n);
      const int ay = y0 + (y1 - y0) * j / n, by = std::max(ay + 1, y0 + (y1 - y0) * (j + 1) / n);
      double s = 0;
      int c = 0;
      for (int y = ay; y < by && y < g.h; ++y) {
        for (int x = ax; x < bx && x < g.w; ++x) {
          s += g.v[static_cast<std::size_t>(y) * g.w + x];
          ++c;
        }
      }
      out[static_cast<std::size_t>(j) * n + i] = static_cast<float>(c ? s / c : 0);
    }
  }
  return out;
}

double correlation(const std::vector<float>& a, const std::vector<float>& b) {
  double ma = 0, mb = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    ma += a[i];
    mb += b[i];
  }
  ma /= a.size();
  mb /= b.size();
  double sab = 0, saa = 0, sbb = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    sab += (a[i] - ma) * (b[i] - mb);
    saa += (a[i] - ma) * (a[i] - ma);
    sbb += (b[i] - mb) * (b[i] - mb);
  }
  if (saa < 1e-6 || sbb < 1e-6) {
    // A flat picture: compare brightness instead.
    return std::fabs(ma - mb) < 24 ? 1.0 : 0.0;
  }
  return sab / std::sqrt(saa * sbb);
}

}  // namespace

std::optional<privacy_finding> thumbnail_finding(std::string_view utf8_path, const metadata& m) noexcept {
  try {
    if (m.s.format != codec::format_name(codec::format_family::jpeg)) return std::nullopt;
    auto bytes = io::read_prefix(utf8_path, kMaxThumbFile + 1);
    if (!bytes || bytes->size() > kMaxThumbFile) return std::nullopt;
    detail::ensure_exiv2();
    auto image = Exiv2::ImageFactory::open(bytes->data(), bytes->size());
    if (!image) return std::nullopt;
    image->readMetadata();
    const Exiv2::ExifThumbC thumb(image->exifData());
    const Exiv2::DataBuf tb = thumb.copy();
    if (tb.size() < 4 || tb.c_data()[0] != 0xFF || tb.c_data()[1] != 0xD8) return std::nullopt;
    auto t = codec::decode_jpeg(std::span<const std::uint8_t>(tb.c_data(), tb.size()), nullptr, 1);
    auto full = codec::decode_jpeg(*bytes, nullptr, 8);
    if (!t || !full || t->width < 8 || t->height < 8 || full->width < 8 || full->height < 8) return std::nullopt;
    const grey gt = to_grey(*t), gi = to_grey(*full);
    int x0 = 0, y0 = 0, x1 = gt.w, y1 = gt.h;
    const double ta = static_cast<double>(gt.w) / gt.h;
    const double ia = static_cast<double>(gi.w) / gi.h;
    std::string why;
    // A thumbnail a few pixels off from rounding is still the same shape.
    if (std::fabs(ta - ia) / ia > 0.08) {
      if (ta > ia) {
        const int w = static_cast<int>(std::lround(gt.h * ia));
        x0 = (gt.w - w) / 2;
        x1 = x0 + w;
      } else {
        const int h = static_cast<int>(std::lround(gt.w / ia));
        y0 = (gt.h - h) / 2;
        y1 = y0 + h;
      }
      if (x1 - x0 < 4 || y1 - y0 < 4 || !bands_black(gt, x0, y0, x1, y1)) {
        why = "The small preview inside the file is a different shape from the picture: it may show what was cropped out";
      }
    }
    if (why.empty()) {
      const double r = correlation(sample(gt, x0, y0, x1, y1, 16), sample(gi, 0, 0, gi.w, gi.h, 16));
      if (r < 0.80) why = "The small preview inside the file shows a different picture from the one you see";
    }
    if (why.empty()) return std::nullopt;
    privacy_finding f;
    f.kind = privacy_kind::thumbnail;
    f.title = title_of(f.kind);
    f.value = why;
    f.source = "EXIF thumbnail";
    f.keys = {"Exif.Thumbnail.JPEGInterchangeFormat"};
    f.copy_drops = true;
    return f;
  } catch (...) {
    return std::nullopt;
  }
}

std::vector<privacy_finding> privacy_scan(std::string_view utf8_path, const metadata& m) noexcept {
  try {
    copy_container c = copy_container::none;
    if (auto head = io::read_prefix(utf8_path, 64)) c = sniff_container(*head);
    auto out = privacy_findings(m, c);
    if (auto t = thumbnail_finding(utf8_path, m)) {
      t->copy_drops = c == copy_container::jpeg;
      out.push_back(std::move(*t));
    }
    return out;
  } catch (...) {
    return {};
  }
}

// ---- The copy --------------------------------------------------------------------

namespace {

fs::path to_path(std::string_view utf8) {
  return fs::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}
std::string to_utf8(const fs::path& p) {
  const std::u8string s = p.u8string();
  return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

struct xmp_job {
  std::vector<std::string> roots;  // erase every key whose root is one of these
};

bool erase_roots(Exiv2::XmpData& x, const xmp_job& j) {
  bool changed = false;
  for (auto it = x.begin(); it != x.end();) {
    const std::string key = it->key();
    const std::string root = xmp_root(key);
    if (std::find(j.roots.begin(), j.roots.end(), root) != j.roots.end()) {
      it = x.erase(it);
      changed = true;
    } else {
      ++it;
    }
  }
  return changed;
}

// strip::plan::xmp: the packet re-serialised by Exiv2 without the keys, padded
// with whitespace to the length it had.
bool rewrite_packet(void* ctx, std::span<std::uint8_t> packet) {
  try {
    const auto& j = *static_cast<const xmp_job*>(ctx);
    std::string text(reinterpret_cast<const char*>(packet.data()), packet.size());
    while (!text.empty() && text.back() == '\0') text.pop_back();
    Exiv2::XmpData x;
    if (Exiv2::XmpParser::decode(x, text) != 0) return false;
    if (!erase_roots(x, j)) return true;
    std::string out;
    if (!x.empty() && Exiv2::XmpParser::encode(out, x, Exiv2::XmpParser::useCompactFormat, 0) != 0) return false;
    if (out.size() > packet.size()) return false;
    const std::size_t pad = packet.size() - out.size();
    const std::size_t end = out.rfind("<?xpacket end");
    if (end != std::string::npos) out.insert(end, pad, ' ');
    else out.append(pad, ' ');
    std::memcpy(packet.data(), out.data(), out.size());
    return true;
  } catch (...) {
    return false;
  }
}

struct built {
  strip::plan plan;
  xmp_job xmp;
  std::vector<privacy_kind> kinds;
};

built build_plan(std::span<const privacy_finding> which, const metadata& m) {
  built b;
  std::set<std::string> roots;
  for (const privacy_finding& f : which) {
    if (!f.copy_drops) continue;
    if (std::find(b.kinds.begin(), b.kinds.end(), f.kind) != b.kinds.end()) continue;
    b.kinds.push_back(f.kind);
    if (f.kind == privacy_kind::thumbnail) {
      b.plan.thumbnail = true;
      continue;
    }
    for (const std::string& key : f.keys) {
      const property* p = nullptr;
      for (const property& q : m.properties) {
        if (q.raw_tag == key) {
          p = &q;
          break;
        }
      }
      if (p == nullptr) continue;
      switch (action_of(*p, f.kind)) {
        case action::gps: b.plan.gps = true; break;
        case action::ifd_tag:
          try {
            const Exiv2::ExifKey k(key);
            if (std::find(b.plan.tags.begin(), b.plan.tags.end(), k.tag()) == b.plan.tags.end()) {
              b.plan.tags.push_back(k.tag());
            }
          } catch (...) {
          }
          break;
        case action::maker_note: b.plan.maker_note = true; break;
        case action::iptc:
          try {
            const Exiv2::IptcKey k(key);
            b.plan.iptc.push_back(static_cast<std::uint16_t>(k.record() << 8 | (k.tag() & 0xFF)));
          } catch (...) {
          }
          break;
        case action::xmp: roots.insert(xmp_root(key)); break;
        case action::png_text: b.plan.png_text.emplace_back(last_name(key)); break;
        case action::c2pa: b.plan.c2pa = true; break;
        case action::clip_location: b.plan.clip_location = true; break;
        case action::clip_people: b.plan.clip_people = true; break;
        case action::none: break;
      }
      // The XMP twin of an EXIF position: a JPEG often carries both.
      if (f.kind == privacy_kind::location) b.plan.gps = true;
    }
  }
  // A position goes from XMP as well, whichever block the read model saw it in.
  if (b.plan.gps) {
    for (const char* k : {"Xmp.exif.GPSLatitude", "Xmp.exif.GPSLongitude", "Xmp.exif.GPSAltitude",
                          "Xmp.exif.GPSAltitudeRef", "Xmp.exif.GPSVersionID", "Xmp.exif.GPSTimeStamp",
                          "Xmp.exif.GPSMapDatum", "Xmp.exif.GPSImgDirection", "Xmp.exif.GPSImgDirectionRef",
                          "Xmp.exif.GPSSpeed", "Xmp.exif.GPSSpeedRef", "Xmp.exif.GPSDestBearing",
                          "Xmp.exif.GPSDestBearingRef", "Xmp.exif.GPSHPositioningError",
                          "Xmp.exif.GPSProcessingMethod", "Xmp.exif.GPSDOP"}) {
      roots.insert(k);
    }
  }
  b.xmp.roots.assign(roots.begin(), roots.end());
  if (!b.xmp.roots.empty()) {
    b.plan.xmp = &rewrite_packet;
    b.plan.xmp_ctx = &b.xmp;
  }
  return b;
}

// Copies `from` to a new sibling temporary, applies `patches`, and gives it
// its final name without replacing anything.
result<std::string> patched_copy(const fs::path& from, const fs::path& to, std::span<const strip::patch> patches) {
  std::error_code ec;
  fs::path tmp = to;
  tmp += ".partial";
  fs::remove(tmp, ec);
  if (!fs::copy_file(from, tmp, fs::copy_options::none, ec) || ec) return err(status::io);
  {
    std::fstream f(tmp, std::ios::in | std::ios::out | std::ios::binary);
    if (!f) {
      fs::remove(tmp, ec);
      return err(status::io);
    }
    static const std::vector<char> kZeros(1 << 16, 0);
    for (const strip::patch& p : patches) {
      f.seekp(static_cast<std::streamoff>(p.offset));
      f.write(reinterpret_cast<const char*>(p.bytes.data()), static_cast<std::streamsize>(p.bytes.size()));
      for (std::uint64_t left = p.zeros; left > 0;) {
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(left, kZeros.size()));
        f.write(kZeros.data(), static_cast<std::streamsize>(n));
        left -= n;
      }
    }
    f.flush();
    if (!f) {
      f.close();
      fs::remove(tmp, ec);
      return err(status::io);
    }
  }
  if (fs::exists(to, ec)) {
    fs::remove(tmp, ec);
    return err(status::io);
  }
  fs::rename(tmp, to, ec);
  if (ec) {
    fs::remove(tmp, ec);
    return err(status::io);
  }
  return to_utf8(to);
}

}  // namespace

result<private_copy> save_private_copy(std::string_view utf8_path, const metadata& m,
                                       std::span<const privacy_finding> which) {
  try {
    detail::ensure_exiv2();
    auto head = io::read_prefix(utf8_path, 64);
    if (!head) return err(status::io);
    const copy_container c = sniff_container(*head);
    if (c == copy_container::none) return err(status::unsupported_format);
    built b = build_plan(which, m);
    if (b.kinds.empty()) return err(status::invalid_arg);

    const fs::path src = to_path(utf8_path);
    const fs::path dir = src.parent_path();
    std::error_code ec;
    const std::string name = io::unique_name(private_copy_name(to_utf8(src.filename())), [&](std::string_view n) {
      std::error_code e2;
      return fs::exists(dir / to_path(n), e2) || fs::exists(to_path(sidecar_path_for(to_utf8(dir / to_path(n)))), e2);
    });
    if (name.empty()) return err(status::io);
    const fs::path dest = dir / to_path(name);

    strip::report rep;
    private_copy out;
    if (c == copy_container::heif || c == copy_container::cr3 || c == copy_container::clip) {
      struct file_source final : parse::byte_source {
        std::ifstream f;
        std::uint64_t n = 0;
        [[nodiscard]] std::uint64_t size() const noexcept override { return n; }
        [[nodiscard]] std::size_t read_at(std::uint64_t off, std::span<std::uint8_t> into) noexcept override {
          if (off >= n) return 0;
          f.clear();
          f.seekg(static_cast<std::streamoff>(off));
          f.read(reinterpret_cast<char*>(into.data()), static_cast<std::streamsize>(into.size()));
          return static_cast<std::size_t>(f.gcount());
        }
      } file;
      file.f.open(src, std::ios::binary);
      file.n = fs::file_size(src, ec);
      if (!file.f || ec) return err(status::io);
      std::vector<strip::patch> patches;
      strip::plan_bmff(file, b.plan, patches, rep);
      if (rep.damaged) return err(status::corrupt);
      auto made = patched_copy(src, dest, patches);
      if (!made) return err(made.error());
      out.path = *made;
    } else {
      const std::uint64_t size = fs::file_size(src, ec);
      if (ec) return err(status::io);
      if (size > kMaxInMemoryCopy) return err(status::unsupported_format);
      auto bytes = io::read_all(utf8_path);
      if (!bytes) return err(bytes.error());
      std::vector<std::uint8_t> result_bytes;
      if (c == copy_container::png) {
        if (!strip::strip_png(*bytes, b.plan, result_bytes, rep)) return err(status::corrupt);
      } else {
        result_bytes = std::move(*bytes);
        if (c == copy_container::jpeg) strip::strip_jpeg(result_bytes, b.plan, rep);
        else strip::strip_tiff(result_bytes, b.plan, /*whole_file=*/true, rep);
      }
      if (rep.damaged) return err(status::corrupt);
      const expected w = io::write_new_atomic(to_utf8(dest), result_bytes);
      if (!w) return err(w.error());
      out.path = to_utf8(dest);
    }
    const auto discard = [&](status s) -> result<private_copy> {
      std::error_code e2;
      fs::remove(to_path(out.path), e2);
      if (out.sidecar) fs::remove(to_path(sidecar_path_for(out.path)), e2);
      return err(s);
    };
    if (rep.xmp_failed > 0) return discard(status::internal);

    // The sidecar goes with the copy, cleaned the same way.
    Exiv2::XmpData side;
    if (detail::load_sidecar(sidecar_path_for(utf8_path), side)) {
      (void)erase_roots(side, b.xmp);
      std::string packet;
      if (!side.empty() && Exiv2::XmpParser::encode(packet, side, Exiv2::XmpParser::omitPacketWrapper, 0) != 0) {
        return discard(status::internal);
      }
      if (!packet.empty()) {
        const std::span<const std::uint8_t> pb(reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size());
        if (!io::write_new_atomic(sidecar_path_for(out.path), pb)) return discard(status::io);
        out.sidecar = true;
      }
    }

    // Read the copy back: everything it set out to drop must be gone.
    auto again = read(out.path);
    if (!again) return discard(status::internal);
    auto left = privacy_findings(*again, c);
    if (auto t = thumbnail_finding(out.path, *again)) left.push_back(std::move(*t));
    for (const privacy_finding& f : left) {
      if (std::find(b.kinds.begin(), b.kinds.end(), f.kind) != b.kinds.end()) return discard(status::internal);
    }
    out.dropped = b.kinds;
    return out;
  } catch (...) {
    return err(status::internal);
  }
}

std::string describe_private_copy(const private_copy& c) {
  const auto word = [](privacy_kind k) -> const char* {
    switch (k) {
      case privacy_kind::location: return "the location";
      case privacy_kind::route: return "the GPS track";
      case privacy_kind::place_names: return "place names";
      case privacy_kind::owner: return "the owner";
      case privacy_kind::creator: return "the creator";
      case privacy_kind::copyright: return "the copyright";
      case privacy_kind::camera_serial: return "the camera serial";
      case privacy_kind::lens_serial: return "the lens serial";
      case privacy_kind::maker_note: return "the maker note";
      case privacy_kind::file_paths: return "folder names";
      case privacy_kind::edit_history: return "the edit history";
      case privacy_kind::ai_prompt: return "the AI prompt";
      case privacy_kind::c2pa_signer: return "the Content Credentials";
      case privacy_kind::thumbnail: return "the hidden thumbnail";
    }
    return "";
  };
  std::string list;
  for (std::size_t i = 0; i < c.dropped.size(); ++i) {
    if (i > 0) list += i + 1 == c.dropped.size() ? " and " : ", ";
    list += word(c.dropped[i]);
  }
  const std::string name = to_utf8(to_path(c.path).filename());
  return "Saved " + name + " without " + list;
}

}  // namespace mv::meta
