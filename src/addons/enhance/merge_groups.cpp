// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/enhance/merge_groups.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>

namespace mv::enhance::merge {
namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

bool ieq(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    char x = a[i], y = b[i];
    if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
    if (x != y) return false;
  }
  return true;
}

std::string_view trim(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\0')) s.remove_suffix(1);
  return s;
}

// A plain decimal ("-12", "2.8", "+0.5"); no exponent, no locale.
std::optional<double> number(std::string_view s) noexcept {
  s = trim(s);
  if (s.empty()) return std::nullopt;
  bool neg = false;
  if (s.front() == '+' || s.front() == '-') {
    neg = s.front() == '-';
    s.remove_prefix(1);
  }
  if (s.empty()) return std::nullopt;
  double v = 0, scale = 0;
  bool digits = false;
  for (const char c : s) {
    if (c == '.' && scale == 0) {
      scale = 1;
    } else if (c >= '0' && c <= '9') {
      digits = true;
      if (scale == 0) {
        v = v * 10 + (c - '0');
      } else {
        scale /= 10;
        v += (c - '0') * scale;
      }
    } else {
      return std::nullopt;
    }
  }
  if (!digits || !std::isfinite(v)) return std::nullopt;
  return neg ? -v : v;
}

// Frames of one merge are within this many stops of "the same" focus: a
// lens's focus distance read back moves a little between identical frames.
bool same_focus(const shot& a, const shot& b) noexcept {
  if (a.focus_m <= 0 || b.focus_m <= 0) return true;  // unknown: no evidence it moved
  if (std::isinf(a.focus_m) && std::isinf(b.focus_m)) return true;
  if (std::isinf(a.focus_m) || std::isinf(b.focus_m)) return false;
  return std::fabs(std::log2(a.focus_m / b.focus_m)) < 0.08;
}

bool same_exposure(const shot& a, const shot& b) noexcept {
  const auto ea = relative_ev(a), eb = relative_ev(b);
  if (!ea || !eb) return true;  // unknown
  return std::fabs(*ea - *eb) < kSameEv;
}

std::int64_t gap_ms(const shot& a, const shot& b) noexcept {
  if (a.taken_ms == 0 || b.taken_ms == 0) return std::numeric_limits<std::int64_t>::max();
  return b.taken_ms - a.taken_ms;
}

// Focus distances that step one way: each frame's focus differs from the
// last, all in one direction (a rail or the camera's focus bracketing).
bool focus_steps(std::span<const shot> run) noexcept {
  if (run.size() < kMinFrames) return false;
  int dir = 0;
  for (std::size_t i = 1; i < run.size(); ++i) {
    const double a = run[i - 1].focus_m, b = run[i].focus_m;
    if (a <= 0 || b <= 0 || (std::isinf(a) && std::isinf(b))) return false;
    if (same_focus(run[i - 1], run[i])) return false;
    const int d = (std::isinf(b) || (!std::isinf(a) && b > a)) ? 1 : -1;
    if (dir != 0 && d != dir) return false;
    dir = d;
  }
  return true;
}

}  // namespace

const char* kind_name(kind k) noexcept {
  switch (k) {
    case kind::hdr: return "hdr";
    case kind::panorama: return "panorama";
    case kind::focus: return "focus";
  }
  return "hdr";
}

std::optional<kind> kind_from(std::string_view s) noexcept {
  for (const kind k : {kind::hdr, kind::panorama, kind::focus}) {
    if (s == kind_name(k)) return k;
  }
  return std::nullopt;
}

std::optional<double> exposure_ev(const shot& s) noexcept {
  if (!(s.exposure_s > 0) || !(s.aperture > 0) || !(s.iso > 0)) return std::nullopt;
  return std::log2(s.exposure_s * s.iso / (s.aperture * s.aperture));
}

std::optional<double> relative_ev(const shot& s) noexcept {
  if (auto e = exposure_ev(s)) return e;
  if (s.has_bias) return s.bias_ev;
  return std::nullopt;
}

bool same_setup(const shot& a, const shot& b) noexcept {
  if (!a.camera.empty() && !b.camera.empty() && a.camera != b.camera) return false;
  if (!a.lens.empty() && !b.lens.empty() && a.lens != b.lens) return false;
  if (a.focal_mm > 0 && b.focal_mm > 0 && std::fabs(a.focal_mm - b.focal_mm) > 0.02 * std::max(a.focal_mm, b.focal_mm)) {
    return false;
  }
  if (a.width > 0 && b.width > 0 && (a.width != b.width || a.height != b.height)) return false;
  return true;
}

void sort_by_time(std::vector<shot>& shots) {
  std::stable_sort(shots.begin(), shots.end(), [](const shot& a, const shot& b) {
    if (a.taken_ms != b.taken_ms) return a.taken_ms < b.taken_ms;
    return a.path < b.path;
  });
}

std::vector<group> exposure_and_focus_groups(std::span<const shot> shots) {
  std::vector<group> out;
  std::size_t i = 0;
  while (i < shots.size()) {
    // The longest run from i of frames that could be one burst.
    std::size_t j = i + 1;
    while (j < shots.size() && same_setup(shots[i], shots[j]) &&
           gap_ms(shots[j - 1], shots[j]) <= std::max(kBracketGapMs, kFocusGapMs)) {
      ++j;
    }
    const std::span<const shot> run = shots.subspan(i, j - i);
    if (run.size() < kMinFrames) {
      i = j;
      continue;
    }
    // Focus stack: exposure flat, focus stepping one way.
    bool flat = true;
    for (std::size_t k = 1; k < run.size(); ++k) flat = flat && same_exposure(run[0], run[k]);
    if (flat && focus_steps(run) && run.size() <= kMaxFocusFrames) {
      out.push_back(group{kind::focus, i, run.size(), 0.7});
      i = j;
      continue;
    }
    // Brackets: cut where an exposure repeats one already in the bracket (a
    // camera shooting 0, -2, +2, 0, -2, +2 made two), where focus moves, or
    // where the gap is longer than a bracket's.
    std::size_t s = i;
    while (s < j) {
      std::vector<double> seen;
      std::size_t e = s;
      bool all_known = true;
      while (e < j) {
        if (e > s && (gap_ms(shots[e - 1], shots[e]) > kBracketGapMs || !same_focus(shots[s], shots[e]))) break;
        const auto ev = relative_ev(shots[e]);
        if (!ev) {
          all_known = false;
          break;
        }
        const bool repeat = std::any_of(seen.begin(), seen.end(), [&](double v) { return std::fabs(v - *ev) < kSameEv; });
        if (repeat) break;
        if (seen.size() >= kMaxHdrFrames) break;
        seen.push_back(*ev);
        ++e;
      }
      const std::size_t n = e - s;
      double lo = 0, hi = 0;
      if (!seen.empty()) {
        lo = *std::min_element(seen.begin(), seen.end());
        hi = *std::max_element(seen.begin(), seen.end());
      }
      // A bracket is set by someone: the camera's bracket mode, a bias that
      // steps, or manual exposure. Automatic exposure that followed the light
      // from one picture to the next is not one.
      bool mode = true, manual = true, biased = false;
      for (std::size_t k = s; k < e; ++k) {
        mode = mode && shots[k].auto_bracket;
        manual = manual && shots[k].manual;
        biased = biased || (shots[k].has_bias && shots[s].has_bias && std::fabs(shots[k].bias_ev - shots[s].bias_ev) >= kSameEv);
      }
      if (n >= kMinFrames && hi - lo >= kBracketStepEv && (mode || manual || biased)) {
        out.push_back(group{kind::hdr, s, n, mode ? 1.0 : 0.7});
        s = e;
      } else {
        s = std::max(s + 1, all_known ? e : s + 1);
      }
    }
    i = j;
  }
  return out;
}

std::vector<group> panorama_runs(std::span<const shot> shots, std::span<const group> taken) {
  std::vector<bool> used(shots.size(), false);
  for (const group& g : taken) {
    for (std::size_t k = g.first; k < g.first + g.count && k < used.size(); ++k) used[k] = true;
  }
  std::vector<group> out;
  std::size_t i = 0;
  while (i < shots.size()) {
    if (used[i]) {
      ++i;
      continue;
    }
    std::size_t j = i + 1;
    while (j < shots.size() && !used[j] && j - i < kMaxPanoFrames && same_setup(shots[i], shots[j]) &&
           same_exposure(shots[i], shots[j]) && same_focus(shots[i], shots[j]) &&
           gap_ms(shots[j - 1], shots[j]) <= kPanoGapMs) {
      ++j;
    }
    if (j - i >= kMinFrames) out.push_back(group{kind::panorama, i, j - i, 0.5});
    i = j;
  }
  return out;
}

bool overlap_ok(const pair_overlap& p) noexcept {
  if (!p.matched) return false;
  if (p.covered < 0.10 || p.covered > 0.92) return false;
  return p.shift >= 0.08;
}

std::vector<group> split_run(const group& run, std::span<const bool> ok) {
  std::vector<group> out;
  std::size_t start = run.first;
  const std::size_t end = run.first + run.count;
  for (std::size_t k = run.first; k + 1 < end; ++k) {
    const std::size_t pair = k - run.first;
    if (pair < ok.size() && ok[pair]) continue;
    if (k + 1 - start >= kMinFrames) out.push_back(group{run.k, start, k + 1 - start, run.confidence});
    start = k + 1;
  }
  if (end - start >= kMinFrames) out.push_back(group{run.k, start, end - start, run.confidence});
  return out;
}

kind guess_kind(std::span<const shot> shots) noexcept {
  double lo = kInf, hi = -kInf;
  bool known = false;
  for (const shot& s : shots) {
    if (const auto ev = relative_ev(s)) {
      lo = std::min(lo, *ev);
      hi = std::max(hi, *ev);
      known = true;
    }
  }
  if (known && hi - lo >= kBracketStepEv) return kind::hdr;
  bool focus_moves = false;
  for (std::size_t i = 1; i < shots.size(); ++i) {
    if (!same_focus(shots[0], shots[i])) focus_moves = true;
  }
  if (focus_moves) return kind::focus;
  return kind::panorama;
}

std::optional<group> group_of(std::span<const group> groups, std::size_t index) noexcept {
  for (const group& g : groups) {
    if (index >= g.first && index < g.first + g.count) return g;
  }
  return std::nullopt;
}

// ---- reading tags ------------------------------------------------------------------

namespace {
constexpr std::array<const char*, 24> kKeys{
    "File.PixelWidth",
    "File.PixelHeight",
    "Exif.Photo.DateTimeOriginal",
    "Exif.Photo.SubSecTimeOriginal",
    "Exif.Photo.ExposureTime",
    "Exif.Photo.FNumber",
    "Exif.Photo.ISOSpeedRatings",
    "Exif.Photo.ExposureBiasValue",
    "Exif.Photo.ExposureMode",
    "Exif.Photo.FocalLength",
    "Exif.Image.Model",
    "Exif.Photo.LensModel",
    "Exif.Photo.SubjectDistance",
    "Exif.Photo.PixelXDimension",
    "Exif.Photo.PixelYDimension",
    "Exif.Image.Orientation",
    "Xmp.aux.ApproximateFocusDistance",
    "Xmp.exif.ExposureBiasValue",
    "Exif.CanonFi.FocusDistanceUpper",
    "Exif.NikonLd3.FocusDistance",
    "Exif.NikonLd2.FocusDistance",
    "Exif.OlympusFi.FocusDistance",
    "Exif.Panasonic.SequenceNumber",
    "Exif.Panasonic.BurstMode",
};
}  // namespace

std::span<const char* const> wanted_keys() noexcept { return kKeys; }

std::optional<double> rational(std::string_view raw) noexcept {
  raw = trim(raw);
  // Exiv2 may give several values ("28/1 28/1"): the first.
  if (const std::size_t sp = raw.find(' '); sp != std::string_view::npos) raw = raw.substr(0, sp);
  const std::size_t slash = raw.find('/');
  if (slash == std::string_view::npos) return number(raw);
  const auto n = number(raw.substr(0, slash));
  const auto d = number(raw.substr(slash + 1));
  if (!n || !d) return std::nullopt;
  if (*d == 0) return std::nullopt;
  if (*n >= 4294967295.0 && *d == 1) return kInf;  // EXIF's "infinity" for SubjectDistance
  return *n / *d;
}

std::int64_t taken_ms_of(std::string_view stamp, std::string_view subsec) noexcept {
  stamp = trim(stamp);
  // "YYYY:MM:DD HH:MM:SS" (also '-' / 'T' from XMP).
  if (stamp.size() < 19) return 0;
  auto num = [&](std::size_t at, std::size_t len) -> int {
    int v = 0;
    for (std::size_t k = at; k < at + len; ++k) {
      const char c = stamp[k];
      if (c < '0' || c > '9') return -1;
      v = v * 10 + (c - '0');
    }
    return v;
  };
  const int y = num(0, 4), mo = num(5, 2), d = num(8, 2), h = num(11, 2), mi = num(14, 2), s = num(17, 2);
  if (y < 1900 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 60) {
    return 0;
  }
  // Days from the civil date (Howard Hinnant's algorithm).
  const int yy = mo <= 2 ? y - 1 : y;
  const int era = (yy >= 0 ? yy : yy - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(yy - era * 400);
  const unsigned doy = static_cast<unsigned>((153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1);
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const std::int64_t days = static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
  std::int64_t ms = ((days * 24 + h) * 60 + mi) * 60000 + static_cast<std::int64_t>(s) * 1000;
  subsec = trim(subsec);
  // "345" is .345 s, "5" is .5 s, "05" is .05 s.
  int frac = 0, digits = 0;
  for (const char c : subsec) {
    if (c < '0' || c > '9') break;
    if (digits < 3) {
      frac = frac * 10 + (c - '0');
      ++digits;
    }
  }
  while (digits > 0 && digits < 3) {
    frac *= 10;
    ++digits;
  }
  return ms + frac;
}

shot shot_from_tags(std::string path, std::span<const tag_pair> tags) {
  std::map<std::string_view, std::string_view> t;
  for (const tag_pair& p : tags) t.emplace(p.key, p.value);
  const auto get = [&](const char* k) -> std::string_view {
    const auto it = t.find(k);
    return it == t.end() ? std::string_view{} : it->second;
  };
  shot s;
  s.path = std::move(path);
  s.taken_ms = taken_ms_of(get("Exif.Photo.DateTimeOriginal"), get("Exif.Photo.SubSecTimeOriginal"));
  if (auto v = rational(get("Exif.Photo.ExposureTime")); v && *v > 0 && std::isfinite(*v)) s.exposure_s = *v;
  if (auto v = rational(get("Exif.Photo.FNumber")); v && *v > 0 && std::isfinite(*v)) s.aperture = *v;
  if (auto v = rational(get("Exif.Photo.ISOSpeedRatings")); v && *v > 0 && std::isfinite(*v)) s.iso = *v;
  auto bias = rational(get("Exif.Photo.ExposureBiasValue"));
  if (!bias) bias = rational(get("Xmp.exif.ExposureBiasValue"));
  if (bias && std::isfinite(*bias)) {
    s.bias_ev = *bias;
    s.has_bias = true;
  }
  if (auto v = rational(get("Exif.Photo.ExposureMode")); v && *v == 2) s.auto_bracket = true;
  if (auto v = rational(get("Exif.Photo.ExposureMode")); v && *v == 1) s.manual = true;
  if (auto v = rational(get("Exif.Photo.FocalLength")); v && *v > 0 && std::isfinite(*v)) s.focal_mm = *v;
  s.camera = std::string(trim(get("Exif.Image.Model")));
  s.lens = std::string(trim(get("Exif.Photo.LensModel")));
  // Focus distance, metres: the maker notes first (they move with each
  // frame of a focus bracket), then EXIF's subject distance and Lightroom's.
  double focus = 0;
  if (auto v = rational(get("Exif.CanonFi.FocusDistanceUpper")); v && *v > 0) {
    focus = *v >= 65535 ? kInf : *v / 100.0;  // centimetres; 0xffff infinity
  } else if (auto n3 = rational(get("Exif.NikonLd3.FocusDistance")); n3 && *n3 > 0) {
    focus = 0.01 * std::pow(10.0, *n3 / 40.0);  // Nikon's log scale
  } else if (auto n2 = rational(get("Exif.NikonLd2.FocusDistance")); n2 && *n2 > 0) {
    focus = 0.01 * std::pow(10.0, *n2 / 40.0);
  } else if (auto o = rational(get("Exif.OlympusFi.FocusDistance")); o && *o > 0) {
    focus = *o;
  } else if (auto sd = rational(get("Exif.Photo.SubjectDistance")); sd && *sd > 0) {
    focus = *sd;
  } else if (auto ax = rational(get("Xmp.aux.ApproximateFocusDistance")); ax && *ax > 0) {
    focus = *ax >= 4294967295.0 ? kInf : *ax;
  }
  s.focus_m = focus;
  // The file's own size first: EXIF often keeps the camera's after a resize.
  const bool own = !get("File.PixelWidth").empty() && !get("File.PixelHeight").empty();
  if (auto w = rational(get(own ? "File.PixelWidth" : "Exif.Photo.PixelXDimension")); w && *w > 0 && *w < 1e6) {
    if (auto h = rational(get(own ? "File.PixelHeight" : "Exif.Photo.PixelYDimension")); h && *h > 0 && *h < 1e6) {
      s.width = static_cast<std::uint32_t>(*w);
      s.height = static_cast<std::uint32_t>(*h);
      if (auto o = rational(get("Exif.Image.Orientation")); o && *o >= 5 && *o <= 8) std::swap(s.width, s.height);
    }
  }
  const std::string_view seq = trim(get("Exif.Panasonic.SequenceNumber"));
  if (!seq.empty() && seq != "0") s.burst = std::string(seq);
  return s;
}

bool is_raw_name(std::string_view path) noexcept {
  const std::size_t dot = path.rfind('.');
  if (dot == std::string_view::npos) return false;
  const std::string_view ext = path.substr(dot + 1);
  for (const char* e : {"dng", "cr2", "cr3", "crw", "nef", "nrw", "arw", "srf", "sr2", "raf", "orf", "rw2", "pef",
                        "srw", "x3f", "3fr", "iiq", "erf", "kdc", "dcr", "mos", "mef", "mrw", "raw", "rwl"}) {
    if (ieq(ext, e)) return true;
  }
  return false;
}

std::vector<std::string> one_per_shot(std::span<const std::string> paths) {
  // The stem with its folder: "dir/IMG_1" for "dir/IMG_1.CR3" and "dir/IMG_1.JPG".
  const auto stem = [](const std::string& p) {
    const std::size_t slash = p.find_last_of("/\\");
    const std::size_t dot = p.rfind('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return p;
    std::string s = p.substr(0, dot);
    for (char& c : s) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
  };
  std::vector<std::string> out;
  std::map<std::string, std::size_t> at;
  for (const std::string& p : paths) {
    const std::string k = stem(p);
    const auto it = at.find(k);
    if (it == at.end()) {
      at.emplace(k, out.size());
      out.push_back(p);
    } else if (is_raw_name(p) && !is_raw_name(out[it->second])) {
      out[it->second] = p;
    }
  }
  return out;
}

namespace {

std::string one_decimal(double v) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.1f", v);
  std::string out = buf;
  if (out.size() > 2 && out.compare(out.size() - 2, 2, ".0") == 0) out.resize(out.size() - 2);
  return out;
}

std::string metres(double m) {
  if (std::isinf(m)) return "infinity";
  return one_decimal(m) + " m";
}

}  // namespace

std::string describe(kind k, std::span<const shot> shots, bool marked) {
  const std::size_t n = shots.size();
  const std::string count = std::to_string(n);
  std::string lead = marked ? count + " marked photos" : std::string();
  switch (k) {
    case kind::hdr: {
      double lo = 0, hi = 0;
      bool any = false;
      for (const shot& s : shots) {
        if (const auto ev = relative_ev(s)) {
          lo = any ? std::min(lo, *ev) : *ev;
          hi = any ? std::max(hi, *ev) : *ev;
          any = true;
        }
      }
      const std::string over = any && hi - lo >= 0.3 ? " over " + one_decimal(hi - lo) + " stops" : std::string();
      return marked ? lead + over : "A bracket of " + count + " photos" + over;
    }
    case kind::focus: {
      double lo = 0, hi = 0;
      bool any = false;
      for (const shot& s : shots) {
        if (s.focus_m > 0) {
          lo = any ? std::min(lo, s.focus_m) : s.focus_m;
          hi = any ? std::max(hi, s.focus_m) : s.focus_m;
          any = true;
        }
      }
      const std::string range = any && hi > lo ? " focused from " + metres(lo) + " to " + metres(hi) : std::string();
      return marked ? lead + range : count + " photos" + (range.empty() ? std::string(" focused at different distances") : range);
    }
    case kind::panorama: {
      std::int64_t span_ms = 0;
      if (n >= 2 && shots.front().taken_ms != 0 && shots.back().taken_ms != 0) {
        span_ms = shots.back().taken_ms - shots.front().taken_ms;
      }
      const std::string over =
          span_ms >= 1500 ? " taken over " + std::to_string((span_ms + 500) / 1000) + " seconds" : std::string();
      return marked ? lead + over : count + " overlapping photos" + over;
    }
  }
  return lead;
}

}  // namespace mv::enhance::merge
