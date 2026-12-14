// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #813: GPX geotagging, the pure half (gpx.h). A small, bounds-checked XML
// scanner rather than a parser: GPX is flat, and only <trkpt> / <rtept> / <wpt>,
// their lat / lon attributes and their <time> / <ele> children matter. No new
// dependency (Exiv2's expat is not exposed to us), no locale (numbers are read
// here, never through strtod, whose decimal point follows LC_NUMERIC).
#include "meta/gpx.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace mv::meta::gpx {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kEarthRadiusM = 6371008.8;  // mean radius (IUGG)

bool space(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string_view trim(std::string_view s) noexcept {
  while (!s.empty() && space(s.front())) s.remove_prefix(1);
  while (!s.empty() && space(s.back())) s.remove_suffix(1);
  return s;
}

// A decimal number, optionally signed, with an optional fraction and exponent,
// and nothing else but surrounding space. Locale-free.
std::optional<double> number(std::string_view s) noexcept {
  s = trim(s);
  if (s.empty() || s.size() > 64) return std::nullopt;
  std::size_t i = 0;
  bool neg = false;
  if (s[i] == '+' || s[i] == '-') neg = s[i++] == '-';
  std::uint64_t mant = 0;
  int exp10 = 0, digits = 0, kept = 0;
  bool dot = false;
  for (; i < s.size(); ++i) {
    const char c = s[i];
    if (c == '.') {
      if (dot) return std::nullopt;
      dot = true;
      continue;
    }
    if (c < '0' || c > '9') break;
    ++digits;
    if (kept < 18) {
      if (mant != 0 || c != '0') ++kept;
      mant = mant * 10 + static_cast<unsigned>(c - '0');
      if (dot) --exp10;
    } else if (!dot) {
      ++exp10;  // digits past the 18th before the point still scale it
    }
  }
  if (digits == 0) return std::nullopt;
  if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
    ++i;
    bool eneg = false;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) eneg = s[i++] == '-';
    int e = 0, ed = 0;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i, ++ed) {
      if (e < 1000) e = e * 10 + (s[i] - '0');
    }
    if (ed == 0) return std::nullopt;
    exp10 += eneg ? -e : e;
  }
  if (i != s.size()) return std::nullopt;
  double v = static_cast<double>(mant);
  if (mant != 0) v *= std::pow(10.0, exp10);
  if (!std::isfinite(v)) return std::nullopt;
  return neg ? -v : v;
}

// Howard Hinnant's days_from_civil.
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) noexcept {
  y -= m <= 2;
  const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  const auto yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

int fixed_digits(std::string_view s, std::size_t& pos, int n) noexcept {
  if (pos + static_cast<std::size_t>(n) > s.size()) return -1;
  int v = 0;
  for (int k = 0; k < n; ++k) {
    const char c = s[pos + static_cast<std::size_t>(k)];
    if (c < '0' || c > '9') return -1;
    v = v * 10 + (c - '0');
  }
  pos += static_cast<std::size_t>(n);
  return v;
}

// "+hh:mm", "+hhmm", "+hh" at `pos` to the end; minutes east.
std::optional<int> offset_tail(std::string_view s, std::size_t pos) noexcept {
  if (pos >= s.size() || (s[pos] != '+' && s[pos] != '-')) return std::nullopt;
  const bool neg = s[pos] == '-';
  ++pos;
  const int h = fixed_digits(s, pos, 2);
  if (h < 0 || h > 18) return std::nullopt;
  int m = 0;
  if (pos < s.size()) {
    if (s[pos] == ':') ++pos;
    m = fixed_digits(s, pos, 2);
    if (m < 0 || m > 59) return std::nullopt;
  }
  if (pos != s.size()) return std::nullopt;
  const int v = h * 60 + m;
  return neg ? -v : v;
}

bool starts(std::string_view s, std::size_t at, std::string_view what) noexcept {
  return at <= s.size() && s.size() - at >= what.size() && s.substr(at, what.size()) == what;
}

std::string_view local_name(std::string_view qname) noexcept {
  const std::size_t colon = qname.rfind(':');
  return colon == std::string_view::npos ? qname : qname.substr(colon + 1);
}

enum class point_kind : std::uint8_t { none, trk, rte, wpt };

point_kind kind_of(std::string_view local) noexcept {
  if (local == "trkpt") return point_kind::trk;
  if (local == "rtept") return point_kind::rte;
  if (local == "wpt") return point_kind::wpt;
  return point_kind::none;
}

// The value of attribute `want` (local name) in a start tag's attribute text.
std::optional<std::string_view> attribute(std::string_view attrs, std::string_view want) noexcept {
  std::size_t i = 0;
  while (i < attrs.size()) {
    while (i < attrs.size() && space(attrs[i])) ++i;
    const std::size_t name_at = i;
    while (i < attrs.size() && !space(attrs[i]) && attrs[i] != '=' && attrs[i] != '/') ++i;
    const std::string_view name = attrs.substr(name_at, i - name_at);
    while (i < attrs.size() && space(attrs[i])) ++i;
    if (i >= attrs.size() || attrs[i] != '=') {
      if (i < attrs.size()) ++i;  // a stray '/' or a value-less name
      continue;
    }
    ++i;
    while (i < attrs.size() && space(attrs[i])) ++i;
    if (i >= attrs.size() || (attrs[i] != '"' && attrs[i] != '\'')) return std::nullopt;
    const char q = attrs[i++];
    const std::size_t value_at = i;
    while (i < attrs.size() && attrs[i] != q) ++i;
    if (i >= attrs.size()) return std::nullopt;
    const std::string_view value = attrs.substr(value_at, i - value_at);
    ++i;
    if (local_name(name) == want) return value;
  }
  return std::nullopt;
}

struct open_point {
  point_kind kind = point_kind::none;
  std::optional<double> lat, lon, ele;
  std::optional<std::int64_t> t;
};

double wrap_lon(double lon) noexcept {
  while (lon > 180.0) lon -= 360.0;
  while (lon < -180.0) lon += 360.0;
  return lon;
}

double rad(double deg) noexcept { return deg * kPi / 180.0; }

}  // namespace

std::optional<std::int64_t> parse_time(std::string_view text) noexcept {
  const std::string_view s = trim(text);
  std::size_t pos = 0;
  const int year = fixed_digits(s, pos, 4);
  if (year < 1 || pos >= s.size() || s[pos] != '-') return std::nullopt;
  ++pos;
  const int month = fixed_digits(s, pos, 2);
  if (month < 1 || month > 12 || pos >= s.size() || s[pos] != '-') return std::nullopt;
  ++pos;
  const int day = fixed_digits(s, pos, 2);
  if (day < 1 || day > 31 || pos >= s.size() || (s[pos] != 'T' && s[pos] != 't' && s[pos] != ' ')) {
    return std::nullopt;
  }
  ++pos;
  const int hour = fixed_digits(s, pos, 2);
  if (hour < 0 || hour > 23 || pos >= s.size() || s[pos] != ':') return std::nullopt;
  ++pos;
  const int minute = fixed_digits(s, pos, 2);
  if (minute < 0 || minute > 59 || pos >= s.size() || s[pos] != ':') return std::nullopt;
  ++pos;
  const int second = fixed_digits(s, pos, 2);
  if (second < 0 || second > 60) return std::nullopt;
  int millis = 0;
  if (pos < s.size() && (s[pos] == '.' || s[pos] == ',')) {
    ++pos;
    int scale = 100, n = 0;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
      millis += (s[pos] - '0') * scale;
      scale /= 10;
      ++pos;
      ++n;
    }
    if (n == 0) return std::nullopt;
  }
  int zone = 0;
  if (pos < s.size()) {
    if ((s[pos] == 'Z' || s[pos] == 'z') && pos + 1 == s.size()) {
      zone = 0;
    } else if (const auto z = offset_tail(s, pos)) {
      zone = *z;
    } else {
      return std::nullopt;
    }
  }
  const std::int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
  const std::int64_t secs = days * 86400 + hour * 3600 + minute * 60 + second - static_cast<std::int64_t>(zone) * 60;
  return secs * 1000 + millis;
}

std::optional<int> zone_of(std::string_view text) noexcept {
  const std::string_view s = trim(text);
  if (s.empty()) return std::nullopt;
  if (s == "Z" || s == "z") return 0;
  if (s.front() == '+' || s.front() == '-') return offset_tail(s, 0);
  // The tail of a full stamp: after a time ("hh:mm"), never a date's '-'.
  if (s.back() == 'Z' || s.back() == 'z') {
    return s.find(':') != std::string_view::npos ? std::optional<int>(0) : std::nullopt;
  }
  const std::size_t sign = s.find_last_of("+-");
  if (sign == std::string_view::npos || sign == 0) return std::nullopt;
  if (s.substr(0, sign).find(':') == std::string_view::npos) return std::nullopt;
  if (s[sign - 1] < '0' || s[sign - 1] > '9') return std::nullopt;
  return offset_tail(s, sign);
}

std::string format_clock(std::int64_t seconds) {
  // Howard Hinnant's civil_from_days.
  std::int64_t days = seconds >= 0 ? seconds / 86400 : -((-seconds + 86399) / 86400);
  const std::int64_t rem = seconds - days * 86400;
  days += 719468;
  const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
  const auto doe = static_cast<unsigned>(days - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const std::int64_t y0 = static_cast<std::int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  const std::int64_t y = y0 + (m <= 2);
  char buf[48];
  std::snprintf(buf, sizeof buf, "%04lld-%02u-%02u %02lld:%02lld:%02lld", static_cast<long long>(y), m, d,
                static_cast<long long>(rem / 3600), static_cast<long long>((rem / 60) % 60),
                static_cast<long long>(rem % 60));
  return buf;
}

std::string format_fixed(double v, int decimals) {
  if (!std::isfinite(v)) return "0";
  decimals = std::clamp(decimals, 0, 9);
  std::int64_t scale = 1;
  for (int k = 0; k < decimals; ++k) scale *= 10;
  const bool neg = v < 0;
  const auto units = static_cast<std::int64_t>(std::llround(std::fabs(v) * static_cast<double>(scale)));
  std::string out = (neg && units != 0) ? "-" : "";
  out += std::to_string(units / scale);
  if (decimals > 0) {
    std::string frac = std::to_string(units % scale);
    out += '.';
    out.append(static_cast<std::size_t>(decimals) - frac.size(), '0');
    out += frac;
  }
  return out;
}

std::string format_zone(int minutes_east) {
  if (minutes_east == 0) return "UTC";
  const int a = std::abs(minutes_east);
  char buf[24];
  std::snprintf(buf, sizeof buf, "UTC%c%02d:%02d", minutes_east < 0 ? '-' : '+', a / 60, a % 60);
  return buf;
}

std::string format_offset(std::int64_t seconds) {
  const std::int64_t a = seconds < 0 ? -seconds : seconds;
  char buf[48];
  std::snprintf(buf, sizeof buf, "%c%02lld:%02lld:%02lld", seconds < 0 ? '-' : '+', static_cast<long long>(a / 3600),
                static_cast<long long>((a / 60) % 60), static_cast<long long>(a % 60));
  return buf;
}

std::optional<std::int64_t> parse_offset(std::string_view text) noexcept {
  std::string_view s = trim(text);
  if (s.empty() || s.size() > 64) return std::nullopt;
  bool neg = false;
  if (s.front() == '+' || s.front() == '-') {
    neg = s.front() == '-';
    s = trim(s.substr(1));
  } else if (starts(s, 0, "\xE2\x88\x92")) {  // U+2212 minus sign
    neg = true;
    s = trim(s.substr(3));
  }
  if (s.empty()) return std::nullopt;
  constexpr std::int64_t kMax = 400LL * 86400;  // more than a year off is a typo
  std::int64_t total = 0;
  if (s.find(':') != std::string_view::npos) {
    // h:mm or h:mm:ss
    std::int64_t parts[3] = {0, 0, 0};
    int n = 0;
    std::size_t i = 0;
    while (i <= s.size()) {
      if (n == 3) return std::nullopt;
      std::size_t j = i;
      while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j;
      if (j == i || j - i > 7) return std::nullopt;
      std::int64_t v = 0;
      for (std::size_t k = i; k < j; ++k) v = v * 10 + (s[k] - '0');
      parts[n++] = v;
      if (j == s.size()) break;
      if (s[j] != ':') return std::nullopt;
      i = j + 1;
      if (i == s.size()) return std::nullopt;
    }
    if (n < 2 || parts[1] > 59 || parts[2] > 59) return std::nullopt;
    total = parts[0] * 3600 + parts[1] * 60 + parts[2];
  } else {
    // "90", "90s", "2h", "1h 5m 3s", "1d 2h"
    std::size_t i = 0;
    int tokens = 0;
    bool bare = false;
    while (i < s.size()) {
      while (i < s.size() && space(s[i])) ++i;
      if (i == s.size()) break;
      std::size_t j = i;
      while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j;
      if (j == i || j - i > 9) return std::nullopt;
      std::int64_t v = 0;
      for (std::size_t k = i; k < j; ++k) v = v * 10 + (s[k] - '0');
      while (j < s.size() && space(s[j])) ++j;
      std::int64_t unit = 1;
      if (j < s.size() && s[j] != ' ' && (s[j] < '0' || s[j] > '9')) {
        switch (s[j]) {
          case 'd': case 'D': unit = 86400; break;
          case 'h': case 'H': unit = 3600; break;
          case 'm': case 'M': unit = 60; break;
          case 's': case 'S': unit = 1; break;
          default: return std::nullopt;
        }
        ++j;
        // "min", "sec", "hr", "hours"...: letters after the unit's first are words of it.
        while (j < s.size() && ((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= 'A' && s[j] <= 'Z'))) ++j;
      } else {
        bare = true;
      }
      ++tokens;
      total += v * unit;
      if (total > kMax) return std::nullopt;
      i = j;
    }
    if (tokens == 0 || (bare && tokens > 1)) return std::nullopt;
  }
  if (total > kMax) return std::nullopt;
  return neg ? -total : total;
}

result<track> parse(std::string_view xml) {
  track out;
  std::vector<fix> trk, other;
  open_point cur;
  enum class want_text : std::uint8_t { none, time, ele } want = want_text::none;
  std::string text;
  bool seen_gpx = false;
  bool too_many = false;

  const auto finish_point = [&] {
    if (cur.kind == point_kind::none) return;
    const bool ok = cur.lat && cur.lon && cur.t && std::isfinite(*cur.lat) && std::isfinite(*cur.lon) &&
                    std::fabs(*cur.lat) <= 90.0 && std::fabs(*cur.lon) <= 180.0;
    if (!ok) {
      // A waypoint without a time is a place, not a fix: not worth counting.
      if (cur.kind == point_kind::trk || cur.t) ++out.skipped;
    } else {
      fix f;
      f.t_ms = *cur.t;
      f.lat = *cur.lat;
      f.lon = *cur.lon;
      if (cur.ele && std::isfinite(*cur.ele) && std::fabs(*cur.ele) < 100000.0) f.ele = cur.ele;
      std::vector<fix>& into = cur.kind == point_kind::trk ? trk : other;
      if (trk.size() + other.size() >= kMaxPoints) {
        too_many = true;
      } else {
        into.push_back(f);
      }
    }
    cur = open_point{};
    want = want_text::none;
  };

  const std::size_t n = xml.size();
  std::size_t i = 0;
  while (i < n && !too_many) {
    if (xml[i] != '<') {
      const std::size_t next = xml.find('<', i);
      const std::size_t end = next == std::string_view::npos ? n : next;
      if (want != want_text::none && text.size() < 256) text.append(xml.substr(i, std::min<std::size_t>(end - i, 256)));
      i = end;
      continue;
    }
    if (starts(xml, i, "<!--")) {
      const std::size_t e = xml.find("-->", i + 4);
      i = e == std::string_view::npos ? n : e + 3;
      continue;
    }
    if (starts(xml, i, "<![CDATA[")) {
      const std::size_t e = xml.find("]]>", i + 9);
      const std::size_t end = e == std::string_view::npos ? n : e;
      if (want != want_text::none && text.size() < 256) {
        text.append(xml.substr(i + 9, std::min<std::size_t>(end - (i + 9), 256)));
      }
      i = e == std::string_view::npos ? n : e + 3;
      continue;
    }
    if (starts(xml, i, "<?")) {
      const std::size_t e = xml.find("?>", i + 2);
      i = e == std::string_view::npos ? n : e + 2;
      continue;
    }
    if (starts(xml, i, "<!")) {
      const std::size_t e = xml.find('>', i + 2);
      i = e == std::string_view::npos ? n : e + 1;
      continue;
    }
    const bool closing = i + 1 < n && xml[i + 1] == '/';
    std::size_t p = i + (closing ? 2 : 1);
    const std::size_t name_at = p;
    while (p < n && !space(xml[p]) && xml[p] != '/' && xml[p] != '>') ++p;
    const std::string_view local = local_name(xml.substr(name_at, p - name_at));
    // The end of the tag, past any quoted attribute value (which may hold '>').
    std::size_t e = p;
    char quote = 0;
    while (e < n) {
      const char c = xml[e];
      if (quote) {
        if (c == quote) quote = 0;
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == '>') {
        break;
      }
      ++e;
    }
    if (e >= n) break;  // a truncated tag ends the file
    const bool self_closing = !closing && e > p && xml[e - 1] == '/';
    const std::string_view attrs = xml.substr(p, (self_closing ? e - 1 : e) - p);
    i = e + 1;

    if (!closing) {
      if (local == "gpx") seen_gpx = true;
      if (local == "trk") ++out.tracks;
      if (local == "trkseg") ++out.segments;
      if (const point_kind k = kind_of(local); k != point_kind::none) {
        finish_point();  // an unclosed point before this one
        cur.kind = k;
        if (const auto v = attribute(attrs, "lat")) cur.lat = number(*v);
        if (const auto v = attribute(attrs, "lon")) cur.lon = number(*v);
        if (self_closing) finish_point();
        continue;
      }
      if (cur.kind != point_kind::none && !self_closing && (local == "time" || local == "ele")) {
        want = local == "time" ? want_text::time : want_text::ele;
        text.clear();
      }
      continue;
    }
    if (want == want_text::time && local == "time") {
      if (!cur.t) cur.t = parse_time(text);
      want = want_text::none;
    } else if (want == want_text::ele && local == "ele") {
      if (!cur.ele) cur.ele = number(text);
      want = want_text::none;
    } else if (cur.kind != point_kind::none && kind_of(local) == cur.kind) {
      finish_point();
    }
  }
  if (too_many) return err(status::invalid_arg);
  finish_point();  // a file cut off inside a point
  if (!seen_gpx) return err(status::unsupported_format);

  if (trk.empty() && !other.empty()) {
    trk = std::move(other);
    out.from_waypoints = true;
  }
  std::stable_sort(trk.begin(), trk.end(), [](const fix& a, const fix& b) { return a.t_ms < b.t_ms; });
  // One fix per instant: the first read wins.
  std::vector<fix> unique;
  unique.reserve(trk.size());
  for (const fix& f : trk) {
    if (!unique.empty() && unique.back().t_ms == f.t_ms) continue;
    unique.push_back(f);
  }
  out.points = std::move(unique);
  return out;
}

double distance_m(double lat1, double lon1, double lat2, double lon2) noexcept {
  const double p1 = rad(lat1), p2 = rad(lat2);
  const double dp = p2 - p1, dl = rad(wrap_lon(lon2 - lon1));
  const double a = std::sin(dp / 2) * std::sin(dp / 2) + std::cos(p1) * std::cos(p2) * std::sin(dl / 2) * std::sin(dl / 2);
  return 2 * kEarthRadiusM * std::asin(std::min(1.0, std::sqrt(a)));
}

match locate(const track& t, std::int64_t utc_ms, std::int64_t max_gap_s) {
  match out;
  if (t.points.empty()) {
    out.why = miss::empty;
    return out;
  }
  const std::int64_t gap_ms = std::max<std::int64_t>(0, max_gap_s) * 1000;
  const auto& pts = t.points;
  const auto it = std::lower_bound(pts.begin(), pts.end(), utc_ms, [](const fix& f, std::int64_t v) { return f.t_ms < v; });
  const auto as_point = [](const fix& f) { return geo_point{f.lat, f.lon, f.ele}; };
  if (it != pts.end() && it->t_ms == utc_ms) {
    out.by = how::exact;
    out.at = as_point(*it);
    return out;
  }
  const fix* after = it != pts.end() ? &*it : nullptr;
  const fix* before = it != pts.begin() ? &*(it - 1) : nullptr;
  if (before && after && after->t_ms - before->t_ms <= gap_ms) {
    const double f = static_cast<double>(utc_ms - before->t_ms) / static_cast<double>(after->t_ms - before->t_ms);
    double dl = after->lon - before->lon;
    if (dl > 180.0) dl -= 360.0;
    if (dl < -180.0) dl += 360.0;
    out.by = how::interpolated;
    out.at.lat = before->lat + (after->lat - before->lat) * f;
    out.at.lon = wrap_lon(before->lon + dl * f);
    if (before->ele && after->ele) {
      out.at.altitude = *before->ele + (*after->ele - *before->ele) * f;
    } else {
      out.at.altitude = f < 0.5 ? (before->ele ? before->ele : after->ele) : (after->ele ? after->ele : before->ele);
    }
    out.gap_ms = std::min(utc_ms - before->t_ms, after->t_ms - utc_ms);
    return out;
  }
  const fix* near = nullptr;
  if (before && after) {
    near = utc_ms - before->t_ms <= after->t_ms - utc_ms ? before : after;
  } else {
    near = before ? before : after;
  }
  const std::int64_t d = near->t_ms > utc_ms ? near->t_ms - utc_ms : utc_ms - near->t_ms;
  if (d <= gap_ms) {
    out.by = how::nearest;
    out.at = as_point(*near);
    out.gap_ms = d;
    return out;
  }
  out.why = before && after ? miss::gap : miss::outside;
  out.gap_ms = d;
  return out;
}

std::optional<offset_estimate> offset_from(const track& t, std::int64_t camera_utc_ms, double lat, double lon) {
  if (t.points.empty() || !std::isfinite(lat) || !std::isfinite(lon)) return std::nullopt;
  struct candidate {
    double d;
    std::int64_t t;
  };
  std::vector<candidate> c;
  c.reserve(t.points.size());
  const double coslat = std::cos(rad(lat));
  // Local flat metres around the place: plenty for "where along this leg".
  const auto xy = [&](const fix& f, double& x, double& y) {
    x = rad(wrap_lon(f.lon - lon)) * coslat * kEarthRadiusM;
    y = rad(f.lat - lat) * kEarthRadiusM;
  };
  const auto& pts = t.points;
  if (pts.size() == 1) {
    c.push_back({distance_m(lat, lon, pts[0].lat, pts[0].lon), pts[0].t_ms});
  }
  for (std::size_t k = 0; k + 1 < pts.size(); ++k) {
    double x0, y0, x1, y1;
    xy(pts[k], x0, y0);
    xy(pts[k + 1], x1, y1);
    const double dx = x1 - x0, dy = y1 - y0;
    const double len2 = dx * dx + dy * dy;
    double f = len2 > 0 ? -(x0 * dx + y0 * dy) / len2 : 0.0;
    f = std::clamp(f, 0.0, 1.0);
    const double px = x0 + dx * f, py = y0 + dy * f;
    const double d = std::sqrt(px * px + py * py);
    const auto tm = pts[k].t_ms + static_cast<std::int64_t>(std::llround(static_cast<double>(pts[k + 1].t_ms - pts[k].t_ms) * f));
    c.push_back({d, tm});
  }
  double best = std::numeric_limits<double>::infinity();
  for (const auto& x : c) best = std::min(best, x.d);
  const double within = std::max(best + 50.0, best * 1.25);
  const candidate* pick = nullptr;
  std::int64_t pick_dt = 0;
  for (const auto& x : c) {
    if (x.d > within) continue;
    const std::int64_t dt = x.t > camera_utc_ms ? x.t - camera_utc_ms : camera_utc_ms - x.t;
    if (!pick || dt < pick_dt || (dt == pick_dt && x.d < pick->d)) {
      pick = &x;
      pick_dt = dt;
    }
  }
  if (!pick) return std::nullopt;
  offset_estimate e;
  e.track_ms = pick->t;
  e.distance_m = pick->d;
  const std::int64_t diff = pick->t - camera_utc_ms;
  e.offset_s = diff >= 0 ? (diff + 500) / 1000 : -((-diff + 500) / 1000);
  return e;
}

std::optional<instant> to_utc(const file_facts& f, int assumed_zone) noexcept {
  if (!f.wall_key) return std::nullopt;
  instant out;
  if (f.file_zone) {
    out.zone = *f.file_zone;
    out.source = zone_source::file;
  } else if (f.is_clip) {
    out.zone = 0;
    out.source = zone_source::clip;
  } else {
    out.zone = assumed_zone;
    out.source = zone_source::assumed;
  }
  out.utc_s = *f.wall_key - static_cast<std::int64_t>(out.zone) * 60;
  return out;
}

const char* verdict_name(verdict v) noexcept {
  switch (v) {
    case verdict::matched: return "matched";
    case verdict::replace: return "replace";
    case verdict::located: return "located";
    case verdict::no_time: return "no_time";
    case verdict::outside: return "outside";
    case verdict::gap: return "gap";
    case verdict::unreadable: return "unreadable";
  }
  return "unreadable";
}

bool writes(verdict v) noexcept { return v == verdict::matched || v == verdict::replace; }

std::vector<planned> plan(const track& t, const std::vector<file_facts>& files, const settings& s) {
  std::vector<planned> out;
  out.reserve(files.size());
  for (const file_facts& f : files) {
    planned p;
    if (!f.readable) {
      p.v = verdict::unreadable;
      out.push_back(p);
      continue;
    }
    const auto when = to_utc(f, s.assumed_zone);
    if (when) {
      p.when = *when;
      p.true_utc_s = when->utc_s + s.offset_s;
      p.m = locate(t, p.true_utc_s * 1000, s.max_gap_s);
    }
    if (f.where && !s.overwrite) {
      p.v = verdict::located;
    } else if (!when) {
      p.v = verdict::no_time;
    } else if (p.m.why == miss::none) {
      p.v = f.where ? verdict::replace : verdict::matched;
    } else {
      p.v = p.m.why == miss::gap ? verdict::gap : verdict::outside;
    }
    out.push_back(p);
  }
  return out;
}

tally count(const std::vector<planned>& p) noexcept {
  tally t;
  for (const planned& x : p) {
    switch (x.v) {
      case verdict::matched: ++t.matched; break;
      case verdict::replace: ++t.matched; ++t.replace; break;
      case verdict::located: ++t.located; break;
      case verdict::no_time: ++t.unmatched; ++t.no_time; break;
      case verdict::outside:
      case verdict::gap: ++t.unmatched; break;
      case verdict::unreadable: ++t.unreadable; break;
    }
  }
  return t;
}

}  // namespace mv::meta::gpx
