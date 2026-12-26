// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The card's rows and words follow PhoneAccessView.swift as it stood on
// 2026-11-14 (its Windows twin had the same words, Shared/PhoneWords.cs). Two
// things a view tree has no control for are drawn another way: a confirmation
// dialog is a row that asks again in place, and a menu is a choice.
#include "addons/phone/screens.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <optional>
#include <string_view>

#include "addons/phone/host_tray.h"
#include "addons/phone/self_host.h"
#include "core/json.h"

namespace mv::phone::card {

namespace {

using json::writer;

constexpr std::uint32_t kClick = 1, kChange = 2, kSubmit = 3;  // MV_SLOT_EVENT_*

struct phone_row {
  std::string name, key;
  bool limited = false, expired = false, guest = false, backup = true;
  std::int64_t expires = 0;
  bool desktop = false;  // a computer: its own share account (self-host-users-smb.md §12)
  std::string share = {};  // "ready", "waiting", "ended" (timed access over, no account left) or ""
  std::string person = {};  // who it belongs to (§13); "" nobody
};
struct person_row {
  std::string name, role;
};
struct folder_row {
  std::string id, label, path;
  bool backup = false, indexed = false;
  std::int64_t limit = 0, reserve = 0, used = 0, room = 0;
  [[nodiscard]] bool catalogue() const { return label == "Catalogue"; }
};
struct host_row {
  bool installed = false, set_up = false, running = false, at_login = false;
  bool paused = false;  // "Tray": hosting turned off
  bool vpn = false, vpn_on = false, tls_failed = false;  // host.json asks; the relay does; the look failed
  std::int64_t service_port = 0, offline = 0;
  std::int64_t relay_port = 0, relay_outside_port = 0, tls_port = 0, tls_outside_port = 0;
  std::string name, duckdns, domain;
  std::vector<std::string> keepers;
  // Today's bytes and the rate now (self_host::host_status), then each device connected.
  std::int64_t read_today = 0, written_today = 0, read_rate = 0, write_rate = 0;
  struct client {
    std::string name, via;
    std::int64_t since = 0, read = 0, written = 0, read_rate = 0, write_rate = 0;
  };
  std::vector<client> clients;
  // Clips the phone can't play (docs/plans/phone-clip-convert.md): the switch, and what the host found.
  bool convert_on = true, convert_available = false, convert_busy = false, convert_helper = false;
  std::string convert_encoder;
  // A Mac's .DS_Store files removed from the shared folders (`host tidy-mac`), and how many so far.
  bool tidy_mac = false;
  std::int64_t tidy_removed = 0;
};
struct user_row {
  std::string name, role;
  bool every_folder = true;
  std::vector<std::string> folders;
  bool applied = false;
};
struct disk_row {
  std::string id, name, facts, refused;
  std::int64_t used = 0, free = 0;
  bool mounted = false;
  std::string used_words, free_words;
};
// A drive kept copied onto another (Keep a copy, the program's host_copy.h).
struct copy_row {
  std::string label, to_name, from_id, to_id, state, line;
};
struct set_row {
  std::string id, name, kind, state, line;
  std::vector<std::string> members;
  [[nodiscard]] bool can_take_a_drive() const {
    return (kind == "mirror" || kind == "parity") && (state == "degraded" || state == "failing");
  }
};
struct drives_listing {
  std::string error;
  std::vector<disk_row> disks;
  std::vector<set_row> sets;
  std::vector<copy_row> copies;
};
struct drive_option {
  std::string choice, title, why_not, space_words, dead_words, speed_words;
  bool offered = false, recommended = false, warning = false;
  [[nodiscard]] bool erases() const { return choice != "separate"; }
};
struct drives_choices {
  std::string not_a_backup;
  std::vector<drive_option> options;
};
struct catalogue_row {
  bool running = false;
  std::string phase, error;
  double fraction = 0;
  std::int64_t published = 0, assets = 0;
};

// The link's state (link::state_json), as the cards read it.
struct view {
  bool starting = false, secondary = false, driftwire = true;
  std::string busy, error, folder, library_name;
  bool local_search = false;
  std::optional<catalogue_row> catalogue;
  bool claimed = false, reachable = true;
  std::string local, public_name, warning;
  std::vector<phone_row> phones;
  std::vector<person_row> people;  // §13
  std::int64_t shares_leaving = 0;  // removed computers' accounts still on the server (§12)
  std::vector<folder_row> folders;
  std::string qr, qr_library, qr_fingerprint;
  std::int64_t qr_expires = 0, qr_for_s = 0;
  bool qr_lock = false;
  std::vector<std::string> added;
  bool other_publisher = false, mismatch = false;
  std::string other_fingerprint, asking_name, asking_key, asking_fingerprint;
  std::string nas_passphrase;
  std::vector<std::string> nas_features;
  std::int64_t unlocked_s = 0, locked_until = 0;
  std::string relay;
  std::optional<host_row> host;
  std::string relay_line, relay_code;  // the VPN's line for the laptop and its code, while shown
  std::int64_t nas_vpn_port = 0;       // the NAS as a VPN host: the port asked for (0: off)
  bool nas_vpn_running = false;
  bool nas_phone_lock = false;  // phones must lock the app (docs/plans/mobile.md §12)
  bool nas_phone_lock_pin = false;  // with the library's lock PIN set
  std::string host_step, host_said;
  std::optional<std::vector<user_row>> users;
  std::vector<std::string> share_addresses;
  std::optional<drives_listing> drives;
  std::optional<drives_choices> choices;
  [[nodiscard]] bool has(std::string_view f) const {
    return std::find(nas_features.begin(), nas_features.end(), f) != nas_features.end();
  }
};

std::string s_of(const json::value& o, std::string_view k) {
  const std::string* s = o.str(k);
  return s ? *s : std::string();
}
std::int64_t i_of(const json::value& o, std::string_view k) {
  const json::value* v = o.find(k);
  if (!v || v->k != json::kind::number) return 0;
  return v->is_integer ? v->i : static_cast<std::int64_t>(v->d);
}
double d_of(const json::value& o, std::string_view k) {
  const json::value* v = o.find(k);
  if (!v || v->k != json::kind::number) return 0;
  return v->is_integer ? static_cast<double>(v->i) : v->d;
}
bool b_of(const json::value& o, std::string_view k, bool fallback = false) { return o.boolean(k).value_or(fallback); }
std::vector<std::string> strings_of(const json::value& o, std::string_view k) {
  std::vector<std::string> out;
  if (const json::value* v = o.find(k); v && v->k == json::kind::array) {
    for (const json::value& e : v->a) {
      if (e.k == json::kind::string) out.push_back(e.s);
    }
  }
  return out;
}

view parse(std::string_view text) {
  view s;
  const auto doc = json::parse(text, 8);
  if (!doc || doc->k != json::kind::object) {
    s.starting = true;
    return s;
  }
  const json::value& o = *doc;
  s.starting = b_of(o, "starting");
  s.secondary = b_of(o, "secondary");
  s.driftwire = b_of(o, "driftwire", true);
  s.busy = s_of(o, "busy");
  s.error = s_of(o, "error");
  s.folder = s_of(o, "folder");
  s.library_name = s_of(o, "library_name");
  s.local_search = b_of(o, "local_search");
  if (const json::value* c = o.find("catalogue"); c && c->k == json::kind::object) {
    catalogue_row r;
    r.running = b_of(*c, "running");
    r.phase = s_of(*c, "phase");
    r.fraction = d_of(*c, "fraction");
    r.error = s_of(*c, "error");
    r.published = i_of(*c, "published");
    r.assets = i_of(*c, "assets");
    s.catalogue = r;
  }
  s.claimed = b_of(o, "claimed");
  s.shares_leaving = i_of(o, "shares_leaving");
  s.reachable = b_of(o, "reachable", true);
  s.local = s_of(o, "local");
  s.public_name = s_of(o, "public");
  s.warning = s_of(o, "warning");
  if (const json::value* v = o.find("devices"); v && v->k == json::kind::array) {
    for (const json::value& d : v->a) {
      if (!d.str("name") || !d.str("key")) continue;
      phone_row p;
      p.name = *d.str("name");
      p.key = *d.str("key");
      p.guest = b_of(d, "guest");
      p.limited = b_of(d, "limited");
      p.expires = i_of(d, "expires");
      p.expired = b_of(d, "expired");
      p.backup = b_of(d, "backup", !p.guest);
      p.desktop = b_of(d, "desktop");
      p.share = s_of(d, "share");
      p.person = s_of(d, "person");
      s.phones.push_back(std::move(p));
    }
  }
  if (const json::value* v = o.find("people"); v && v->k == json::kind::array) {
    for (const json::value& d : v->a) {
      if (d.str("name")) s.people.push_back({*d.str("name"), s_of(d, "role")});
    }
  }
  if (const json::value* v = o.find("folders"); v && v->k == json::kind::array) {
    for (const json::value& d : v->a) {
      if (!d.str("id") || !d.str("label") || !d.str("path")) continue;
      folder_row f;
      f.id = *d.str("id");
      f.label = *d.str("label");
      f.path = *d.str("path");
      f.backup = b_of(d, "backup");
      f.limit = i_of(d, "limit");
      f.reserve = i_of(d, "reserve");
      f.used = i_of(d, "used");
      f.room = i_of(d, "room");
      f.indexed = b_of(d, "indexed");
      s.folders.push_back(std::move(f));
    }
  }
  s.qr = s_of(o, "qr");
  s.qr_library = s_of(o, "qr_library");
  s.qr_fingerprint = s_of(o, "qr_fingerprint");
  s.qr_expires = i_of(o, "qr_expires");
  s.qr_for_s = i_of(o, "qr_for_s");
  s.qr_lock = b_of(o, "qr_lock");
  s.added = strings_of(o, "added");
  s.other_publisher = b_of(o, "other_publisher");
  s.mismatch = b_of(o, "mismatch");
  s.other_fingerprint = s_of(o, "other_fingerprint");
  s.asking_name = s_of(o, "asking_name");
  s.asking_key = s_of(o, "asking_key");
  s.asking_fingerprint = s_of(o, "asking_fingerprint");
  s.nas_passphrase = s_of(o, "nas_passphrase");
  s.nas_features = strings_of(o, "nas_features");
  s.unlocked_s = i_of(o, "unlocked_s");
  s.locked_until = i_of(o, "locked_until");
  s.relay = s_of(o, "relay");
  if (const json::value* h = o.find("host"); h && h->k == json::kind::object) {
    host_row r;
    r.installed = b_of(*h, "installed");
    r.set_up = b_of(*h, "set_up");
    r.running = b_of(*h, "running");
    r.at_login = b_of(*h, "at_login");
    r.service_port = i_of(*h, "service_port");
    r.offline = i_of(*h, "offline");
    r.name = s_of(*h, "name");
    r.duckdns = s_of(*h, "duckdns");
    r.domain = s_of(*h, "domain");
    r.keepers = strings_of(*h, "keepers");
    r.paused = b_of(*h, "paused");
    if (const json::value* t = h->find("today"); t && t->k == json::kind::object) {
      r.read_today = i_of(*t, "read");
      r.written_today = i_of(*t, "written");
      r.read_rate = i_of(*t, "read_rate");
      r.write_rate = i_of(*t, "write_rate");
    }
    if (const json::value* c = h->find("clients"); c && c->k == json::kind::array) {
      for (const json::value& v : c->a) {
        if (v.k != json::kind::object || s_of(v, "name").empty()) continue;
        r.clients.push_back({s_of(v, "name"), s_of(v, "via"), i_of(v, "since"), i_of(v, "read"), i_of(v, "written"),
                             i_of(v, "read_rate"), i_of(v, "write_rate")});
      }
    }
    r.convert_on = h->find("convert_on") ? b_of(*h, "convert_on") : true;
    r.convert_available = b_of(*h, "convert_available");
    r.convert_busy = b_of(*h, "convert_busy");
    r.convert_helper = b_of(*h, "convert_helper");
    r.convert_encoder = s_of(*h, "convert_encoder");
    r.tidy_mac = b_of(*h, "tidy_mac");
    r.tidy_removed = i_of(*h, "tidy_removed");
    r.vpn = b_of(*h, "vpn");
    r.vpn_on = b_of(*h, "vpn_on");
    r.tls_failed = b_of(*h, "tls_failed");
    r.relay_port = i_of(*h, "relay_port");
    r.relay_outside_port = i_of(*h, "relay_outside_port");
    r.tls_port = i_of(*h, "tls_port");
    r.tls_outside_port = i_of(*h, "tls_outside_port");
    s.host = r;
  }
  s.host_step = s_of(o, "host_step");
  s.host_said = s_of(o, "host_said");
  s.relay_line = s_of(o, "relay_line");
  s.relay_code = s_of(o, "relay_code");
  s.nas_vpn_port = i_of(o, "nas_vpn_port");
  s.nas_vpn_running = b_of(o, "nas_vpn_running");
  s.nas_phone_lock = b_of(o, "nas_phone_lock");
  s.nas_phone_lock_pin = b_of(o, "nas_phone_lock_pin");
  if (const json::value* v = o.find("users"); v && v->k == json::kind::array) {
    std::vector<user_row> list;
    for (const json::value& u : v->a) {
      if (!u.str("name") || !u.str("role")) continue;
      user_row r;
      r.name = *u.str("name");
      r.role = *u.str("role");
      if (const json::value* f = u.find("folders"); f && f->k == json::kind::array) {
        r.every_folder = false;
        r.folders = strings_of(u, "folders");
      }
      r.applied = b_of(u, "applied");
      list.push_back(std::move(r));
    }
    s.users = std::move(list);
  }
  s.share_addresses = strings_of(o, "share_addresses");
  if (const json::value* d = o.find("drives"); d && d->k == json::kind::object) {
    drives_listing l;
    l.error = s_of(*d, "error");
    if (const json::value* v = d->find("disks"); v && v->k == json::kind::array) {
      for (const json::value& k : v->a) {
        if (s_of(k, "id").empty()) continue;
        disk_row r;
        r.id = s_of(k, "id");
        r.name = s_of(k, "name");
        r.facts = s_of(k, "facts");
        r.refused = s_of(k, "refused");
        r.used = k.integer("used").value_or(0);
        r.free = k.integer("free").value_or(0);
        r.mounted = b_of(k, "mounted");
        r.used_words = s_of(k, "used_words");
        r.free_words = s_of(k, "free_words");
        l.disks.push_back(std::move(r));
      }
    }
    if (const json::value* v = d->find("sets"); v && v->k == json::kind::array) {
      for (const json::value& e : v->a) {
        if (!e.str("id")) continue;
        set_row r{s_of(e, "id"), s_of(e, "name"), s_of(e, "kind"), s_of(e, "state"), s_of(e, "line"), {}};
        if (const json::value* m = e.find("members"); m && m->k == json::kind::array) {
          for (const json::value& x : m->a) r.members.push_back(s_of(x, "id"));
        }
        l.sets.push_back(std::move(r));
      }
    }
    if (const json::value* v = d->find("copies"); v && v->k == json::kind::array) {
      for (const json::value& e : v->a) {
        if (s_of(e, "label").empty()) continue;
        l.copies.push_back({s_of(e, "label"), s_of(e, "to_name"), s_of(e, "from_id"), s_of(e, "to_id"), s_of(e, "state"),
                            s_of(e, "line")});
      }
    }
    s.drives = std::move(l);
  }
  if (const json::value* c = o.find("drives_choices"); c && c->k == json::kind::object) {
    drives_choices ch;
    ch.not_a_backup = s_of(*c, "not_a_backup");
    if (const json::value* v = c->find("options"); v && v->k == json::kind::array) {
      for (const json::value& e : v->a) {
        if (!e.str("choice")) continue;
        drive_option p;
        p.choice = s_of(e, "choice");
        p.title = s_of(e, "title");
        p.offered = b_of(e, "offered");
        p.why_not = s_of(e, "why_not");
        p.recommended = b_of(e, "recommended");
        p.warning = b_of(e, "warning");
        p.space_words = s_of(e, "space_words");
        p.dead_words = s_of(e, "dead_words");
        p.speed_words = s_of(e, "speed_words");
        ch.options.push_back(std::move(p));
      }
    }
    s.choices = std::move(ch);
  }
  return s;
}

std::string trim(std::string_view t) {
  std::size_t a = 0, b = t.size();
  while (a < b && (t[a] == ' ' || t[a] == '\t' || t[a] == '\n' || t[a] == '\r')) ++a;
  while (b > a && (t[b - 1] == ' ' || t[b - 1] == '\t' || t[b - 1] == '\n' || t[b - 1] == '\r')) --b;
  return std::string(t.substr(a, b - a));
}

std::string clock_text(std::int64_t unix_s) {
  const std::time_t t = static_cast<std::time_t>(unix_s);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[32];
  std::strftime(buf, sizeof buf, "%H:%M", &tm);
  return buf;
}

std::string weekday_clock(std::int64_t unix_s) {
  const std::time_t t = static_cast<std::time_t>(unix_s);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[48];
  std::strftime(buf, sizeof buf, "%a %H:%M", &tm);
  return buf;
}

std::string with_commas(std::int64_t n) {
  std::string digits = std::to_string(n < 0 ? -n : n), out;
  for (std::size_t i = 0; i < digits.size(); ++i) {
    if (i && (digits.size() - i) % 3 == 0) out += ',';
    out += digits[i];
  }
  return n < 0 ? "-" + out : out;
}

// ---- the tree's pieces --------------------------------------------------------------------

void text(writer& w, const std::string& id, const std::string& s, const char* style = "body") {
  w.begin_object().key("type").string("text").key("id").string(id).key("text").string(s.empty() ? " " : s);
  w.key("style").string(style).end_object();
}
void copyable(writer& w, const std::string& id, const std::string& s, const char* style, const std::string& label) {
  w.begin_object().key("type").string("text").key("id").string(id).key("text").string(s.empty() ? " " : s);
  w.key("style").string(style).key("copyable").boolean(true).key("label").string(label).end_object();
}
void button(writer& w, const std::string& id, const std::string& label, bool disabled = false,
            const char* style = "plain", const std::string& name = {}) {
  w.begin_object().key("type").string("button").key("id").string(id).key("label").string(label);
  w.key("style").string(style);
  if (!name.empty()) w.key("help").string(name);
  if (disabled) w.key("disabled").boolean(true);
  w.end_object();
}
void field(writer& w, const std::string& id, const std::string& label, const std::string& value,
           const std::string& placeholder, bool disabled = false) {
  w.begin_object().key("type").string("text_field").key("id").string(id).key("label").string(label);
  w.key("value").string(value).key("placeholder").string(placeholder);
  if (disabled) w.key("disabled").boolean(true);
  w.end_object();
}
// Never a value: what is typed goes to the add-on and nowhere else.
void secure(writer& w, const std::string& id, const std::string& label, const std::string& placeholder = {}) {
  w.begin_object().key("type").string("text_field").key("id").string(id).key("label").string(label);
  w.key("value").string("").key("secure").boolean(true);
  if (!placeholder.empty()) w.key("placeholder").string(placeholder);
  w.end_object();
}
void pick_folder(writer& w, const std::string& id, const std::string& label, const std::string& value,
                 const std::string& placeholder, bool disabled) {
  w.begin_object().key("type").string("text_field").key("id").string(id).key("label").string(label);
  w.key("value").string(value).key("placeholder").string(placeholder).key("pick").string("folder");
  if (disabled) w.key("disabled").boolean(true);
  w.end_object();
}
void toggle(writer& w, const std::string& id, const std::string& label, bool value, bool disabled = false) {
  w.begin_object().key("type").string("toggle").key("id").string(id).key("label").string(label);
  w.key("value").boolean(value);
  if (disabled) w.key("disabled").boolean(true);
  w.end_object();
}
struct option {
  std::string id, text;
};
void choice(writer& w, const std::string& id, const std::string& label, const std::vector<option>& options,
            const std::string& value, bool disabled = false) {
  w.begin_object().key("type").string("choice").key("id").string(id).key("label").string(label);
  w.key("options").begin_array();
  for (const option& o : options) w.begin_object().key("id").string(o.id).key("text").string(o.text).end_object();
  w.end_array().key("value").string(value);
  if (disabled) w.key("disabled").boolean(true);
  w.end_object();
}
void progress(writer& w, const std::string& id, const std::string& label, double value) {
  w.begin_object().key("type").string("progress").key("id").string(id).key("label").string(label);
  w.key("value").number(value).key("detail").string(label).end_object();
}
void stack(writer& w, const std::string& id, int spacing, const char* axis = "vertical", const char* look = nullptr) {
  w.begin_object().key("type").string("stack").key("id").string(id).key("axis").string(axis);
  w.key("spacing").integer(spacing).key("align").string(axis[0] == 'h' ? "center" : "fill");
  if (look) w.key("look").string(look);
  w.key("children").begin_array();
}
void end(writer& w) { w.end_array().end_object(); }

// A Settings row: the title and its line, then the row's controls (call end()).
void row(writer& w, const std::string& id, const std::string& title, const std::string& detail) {
  stack(w, id, 4, "vertical");
  text(w, id + "_t", title, "body");
  if (!detail.empty()) text(w, id + "_d", detail, "secondary");
  stack(w, id + "_c", 8, "horizontal");
}
void end_row(writer& w) {
  end(w);  // controls
  end(w);  // row
}

// A section of the claimed card: its heading with a glyph (contribution API 16),
// then a card that holds its rows (call end_section()).
void section(writer& w, const std::string& id, const char* symbol, const std::string& title) {
  stack(w, id + "_section", 8, "vertical");
  w.begin_object().key("type").string("text").key("id").string(id + "_heading").key("text").string(title);
  w.key("style").string("heading").key("symbol").string(symbol).end_object();
  stack(w, id, 16, "vertical", "card");
}
void end_section(writer& w) {
  end(w);  // card
  end(w);  // section
}

// A button that leads with a glyph.
void sym_button(writer& w, const std::string& id, const std::string& label, const char* symbol, bool disabled,
                const char* style = "plain", const std::string& name = {}) {
  w.begin_object().key("type").string("button").key("id").string(id).key("label").string(label);
  w.key("style").string(style).key("symbol").string(symbol);
  if (!name.empty()) w.key("help").string(name);
  if (disabled) w.key("disabled").boolean(true);
  w.end_object();
}

// A line led by a glyph (contribution API 16).
void sym_text(writer& w, const std::string& id, const std::string& s, const char* symbol, const char* style = "body") {
  w.begin_object().key("type").string("text").key("id").string(id).key("text").string(s.empty() ? " " : s);
  w.key("style").string(style).key("symbol").string(symbol).end_object();
}

// "1.2 GB", "340 MB", "0 B": the tray menu's words, so the card and the menu agree.
std::string bytes(std::int64_t n) { return host_tray::bytes_words(static_cast<std::uint64_t>(std::max<std::int64_t>(n, 0))); }

// "reading 1.2 MB/s, writing 4 MB/s", "" when idle. Read and written are the
// device's: what it read from this computer, what it wrote to it.
std::string rate_words(std::int64_t read_rate, std::int64_t write_rate) {
  std::string out;
  if (read_rate > 0) out = "reading " + bytes(read_rate) + "/s";
  if (write_rate > 0) out += (out.empty() ? "writing " : ", writing ") + bytes(write_rate) + "/s";
  return out;
}

// A name a link picture takes (64 bytes at most), cut where a character starts.
std::string name_clip(const std::string& s) {
  if (s.size() <= 60) return s;
  std::size_t at = 60;
  while (at > 0 && (static_cast<unsigned char>(s[at]) & 0xC0) == 0x80) --at;
  return s.substr(0, at);
}

// What a keeper's line is about ("router: …", "DuckDNS: …"), as a glyph.
const char* keeper_symbol(std::string_view line) {
  const auto starts = [&](std::string_view k) { return line.substr(0, k.size()) == k; };
  if (starts("DuckDNS") || starts("router")) return "globe";
  if (starts("drives")) return "drive";
  if (starts("certificate") || starts("vpn") || starts("VPN")) return "lock";
  if (starts("copy")) return "sync";
  return "info";
}

// The running server's traffic: today's totals and the rate now, then a card
// per device connected, with a picture of the link while bytes move (the same
// `link` node a transfer draws, so both hosts draw it alike), then what the
// keepers said (the router, DuckDNS, drives, the certificate, copies), a line
// each with its glyph. The words that change every few seconds (rates, bytes)
// are text nodes with fixed ids, so the host updates them in place; a link
// appears or goes only when a device starts or stops moving bytes.
void host_usage_rows(writer& w, const host_row& h, const std::string& server) {
  constexpr std::size_t kCards = 8;
  if (!h.paused || h.read_today > 0 || h.written_today > 0) {
    std::string today = "Today: " + bytes(h.read_today) + " read, " + bytes(h.written_today) + " written";
    if (const std::string now = rate_words(h.read_rate, h.write_rate); !now.empty()) today += " \xC2\xB7 " + now;
    sym_text(w, "host_today", today, "clock", "secondary");
  }
  if (!h.paused) {
    sym_text(w, "host_clients", h.clients.empty() ? std::string("No devices connected")
                                : h.clients.size() == 1 ? std::string("1 device connected")
                                                        : std::to_string(h.clients.size()) + " devices connected",
             "phone", "heading");
    for (std::size_t i = 0; i < h.clients.size() && i < kCards; ++i) {
      const host_row::client& c = h.clients[i];
      const std::string id = "hc" + std::to_string(i);
      const std::string name = name_clip(c.name);
      const std::string via = c.via == "home" ? "Home network" : c.via == "relay" ? "Through your relay" : "Over the internet";
      const std::string since = c.since > 0 ? via + " since " + clock_text(c.since) : via;
      const std::string totals = bytes(c.read) + " read, " + bytes(c.written) + " written";
      const std::string now = rate_words(c.read_rate, c.write_rate);
      stack(w, id, 6, "vertical", "card");
      text(w, id + "_t", now.empty() ? name : name + " \xC2\xB7 " + now, "body");
      if (!now.empty()) {
        // The server on the left, the device on the right; the dots go the way
        // most of the bytes go.
        w.begin_object().key("type").string("link").key("id").string(id + "_link");
        w.key("label").string(name + " and " + server);
        w.key("via").string(c.via == "home" ? "wifi" : c.via == "relay" ? "relay" : "internet");
        w.key("state").string("moving");
        w.key("direction").string(c.write_rate > c.read_rate ? "receive" : "send");
        w.key("from").string(name_clip(server)).key("to").string(name);
        w.key("caption").string(since).end_object();
        text(w, id + "_d", "Today: " + totals, "secondary");
      } else {
        text(w, id + "_d", since + " \xC2\xB7 idle \xC2\xB7 today " + totals, "secondary");
      }
      end(w);
    }
    if (h.clients.size() > kCards) {
      const std::size_t more = h.clients.size() - kCards;
      text(w, "hc_more", "and " + std::to_string(more) + (more == 1 ? " more device" : " more devices"), "secondary");
    }
  }
  for (std::size_t i = 0; i < h.keepers.size(); ++i) {
    sym_text(w, "hk" + std::to_string(i), h.keepers[i], keeper_symbol(h.keepers[i]), "secondary");
  }
}

// The VPN's status line for this computer as the server (`host vpn on|off`) and
// for a NAS that offers it: the VPN add-on's Host section (vpn_state).
std::string host_vpn_line(const host_row& h, const std::string& me) {
  if (!h.vpn) {
    return "Off. On, your laptop's VPN leaves through " + me +
           " when you're away, so sites see your home's address. Never a way into your home network.";
  }
  if (!h.running) return "On once the server runs.";
  if (!h.vpn_on) return "Turning on\xE2\x80\xA6";
  std::string line;
  if (h.tls_port > 0 && !h.tls_failed) {
    // The web-site look (on by default) is what the code points at: 443 from outside when the router gave it.
    const std::int64_t port = h.tls_outside_port > 0 ? h.tls_outside_port : h.tls_port;
    line = "On \xC2\xB7 looks like a web site on port " + std::to_string(port);
  } else {
    const std::int64_t port = h.relay_outside_port > 0 ? h.relay_outside_port : h.relay_port;
    line = "On \xC2\xB7 relay port " + std::to_string(port);
    if (h.tls_port > 0) line += " \xC2\xB7 the web-site look couldn't listen on port " + std::to_string(h.tls_port);
  }
  if (h.duckdns.empty() && h.domain.empty()) line += "\nWithout a DuckDNS name it works on your home network only.";
  return line;
}

std::string nas_vpn_line(const view& s) {
  if (s.nas_vpn_port == 0) {
    return "Off. On, your laptop's VPN leaves through your server when you're away, so sites see your home's "
           "address. Never a way into your home network.";
  }
  if (!s.nas_vpn_running) return "On, but your server couldn't listen on port " + std::to_string(s.nas_vpn_port) + ".";
  return "On \xC2\xB7 port " + std::to_string(s.nas_vpn_port) +
         ". Forward it on your router as you did the service's port (DSM offers it).";
}

// A folder path the server takes (wire/serve.cpp add_root): /… on a NAS or a
// Mac, X:\… or X:/… on a Windows server.
bool server_path(std::string_view p) {
  return !p.empty() && (p.front() == '/' || (p.size() > 2 && p[1] == ':' && (p[2] == '\\' || p[2] == '/')));
}

// A row's id from what it stands for, not its place: a click on a tree drawn
// before the list changed still reaches that phone or folder (or none).
std::string row_hash(const char* prefix, const std::string& of) {
  std::uint64_t h = 1469598103934665603ull;  // FNV-1a
  for (unsigned char c : of) {
    h ^= c;
    h *= 1099511628211ull;
  }
  char buf[24];
  std::snprintf(buf, sizeof buf, "%s%016llx", prefix, static_cast<unsigned long long>(h));
  return buf;
}

std::string short_key(const std::string& key) { return key.substr(0, std::min<std::size_t>(8, key.size())); }

const std::vector<std::pair<const char*, std::int64_t>>& durations() {
  static const std::vector<std::pair<const char*, std::int64_t>> d{
      {"1 hour", 3600}, {"24 hours", 86400}, {"7 days", 7 * 86400}, {"30 days", 30 * 86400}};
  return d;
}
constexpr const char* kUnlimited = "Until I remove it";
// A backup folder with no storage limit of its own (serve_wire.h kNoLimit, INT64_MAX):
// what the server says; the card sends the link "none" for it.
constexpr std::int64_t kNoLimit = INT64_MAX;
constexpr std::size_t kRelayKeyMinimum = 16;  // as driftwire-relay takes it

std::string typed_for(const drives_state& d, const std::string& id) {
  for (const auto& [k, v] : d.typed) {
    if (k == id) return v;
  }
  return {};
}

std::string joined(const std::vector<std::string>& v, const char* sep) {
  std::string out;
  for (const std::string& x : v) {
    if (!out.empty()) out += sep;
    out += x;
  }
  return out;
}

// This computer -> Drives: the copies kept and the sets' health (Replace a
// drive) always show. Set up drives asks first what the drives are for, in
// plain words, then shows only that choice's rows:
//   Back up a drive (Keep a copy, docs/plans/self-host-drives-keep-a-copy.md):
//     one drive copied onto another and kept up to date. Nothing is erased, so
//     no name is typed. Recommended, so first.
//   Share drives as they are (the program's Separate): each its own folder.
//   Combine drives: the RAID ways under "RAID is not a backup". Each drive's
//     name is typed before Erase and combine is enabled (the program checks the
//     names again; the OS asks for an administrator).
bool in_a_copy(const drives_listing& l, const std::string& id) {
  for (const copy_row& c : l.copies) {
    if (c.from_id == id || c.to_id == id) return true;
  }
  return false;
}

// A kept copy's row: how it stands first ("Up to date", "Paused: …"), then what
// it does. The program's line ("Copy on “X”: copying, …") gives the details;
// with the server off nothing copies, whatever the copy's state last was.
std::string copy_detail(const copy_row& c, bool running, bool mac) {
  std::string said = c.line;
  const std::string prefix = "Copy on \xE2\x80\x9C" + c.to_name + "\xE2\x80\x9D: ";
  if (said.rfind(prefix, 0) == 0) said.erase(0, prefix.size());
  if (!said.empty() && said[0] >= 'a' && said[0] <= 'z') said[0] = static_cast<char>(said[0] - 'a' + 'A');
  std::string state;
  if (!running) {
    state = "Paused: the server is off, so nothing is copied.";
    if (c.state != "waiting" && !said.empty()) state += " Last check: " + said;
  } else if (c.state == "waiting") {
    state = "Starting\xE2\x80\xA6";
  } else {
    state = said;
  }
  return state + "\nChanges are copied every 15 minutes while the server is on. Files deleted or saved over stay in "
                 "the copy's " +
         std::string(mac ? "Trash" : "Recycle Bin") + " for 30 days.";
}

// The first question: what the drives are for.
void purpose_cards(writer& w, bool idle) {
  struct purpose {
    const char *id, *title, *tag, *what, *help;
  };
  static const purpose kPurposes[] = {
      {"dr_for_copy", "Back up a drive", "Recommended",
       "Keeps a copy of one drive on another, up to date. Nothing is erased.",
       "Copy one drive onto another and keep it up to date"},
      {"dr_for_share", "Share drives as they are", nullptr,
       "Each drive becomes its own folder for your phone. Nothing is erased.", "Share each drive as it is"},
      {"dr_for_combine", "Combine drives", "Erases the drives",
       "Makes one drive from two or more (RAID: mirror, stripe, parity). Everything on them is erased.",
       "Erase two or more drives and combine them into one"},
  };
  text(w, "dr_for_t", "What are the drives for?", "heading");
  stack(w, "dr_for", 8, "horizontal");
  for (const purpose& p : kPurposes) {
    stack(w, std::string(p.id) + "_card", 6, "vertical", "card");
    text(w, std::string(p.id) + "_t", p.title, "heading");
    if (p.tag) text(w, std::string(p.id) + "_tag", p.tag, "caption");
    text(w, std::string(p.id) + "_what", p.what, "secondary");
    button(w, p.id, "Choose", !idle, "plain", p.help);
    end(w);
  }
  end(w);
}

// Back up a drive: which drive, onto which, whether it fits, Start backing up.
void backup_rows(writer& w, const drives_listing& l, drives_state& d, bool idle, bool mac) {
  d.copy_drawn.clear();
  d.copy_to_drawn.clear();
  std::vector<const disk_row*> disks;
  for (const disk_row& k : l.disks) {
    if (!in_a_copy(l, k.id)) disks.push_back(&k);
  }
  if (disks.size() < 2) {
    row(w, "dr_keep_none", "Connect a second drive",
        "A backup needs the drive with your photos and another to copy onto. Connect them, then choose Check again.");
    button(w, "dr_check", "Check again", !idle);
    end_row(w);
    return;
  }
  // Unchosen: the drive with most on it, onto the one with most room.
  const disk_row* from = nullptr;
  for (const disk_row* k : disks) {
    if (k->id == d.copy_from) from = k;
  }
  if (!from) {
    from = disks[0];
    for (const disk_row* k : disks) {
      if (k->used > from->used) from = k;
    }
  }
  const disk_row* to = nullptr;
  for (const disk_row* k : disks) {
    if (k != from && k->id == d.copy_to) to = k;
  }
  if (!to) {
    for (const disk_row* k : disks) {
      if (k != from && (!to || k->free > to->free)) to = k;
    }
  }
  d.copy_drawn = from->id;
  d.copy_to_drawn = to->id;
  std::vector<option> froms, tos;
  for (const disk_row* k : disks) {
    froms.push_back({k->id, k->name});
    if (k != from) tos.push_back({k->id, k->name});
  }
  row(w, "dr_keep_from_row", "Back up", "The drive with your photos. It is only read, never changed.");
  choice(w, "dr_keep_from", "Back up", froms, from->id, !idle);
  end_row(w);
  row(w, "dr_keep_to_row", "Onto", "Files already on it are left alone.");
  choice(w, "dr_keep_to", "Onto", tos, to->id, !idle);
  end_row(w);
  const bool mounted = from->mounted && to->mounted;
  const bool fits = from->used <= to->free;
  std::string why;
  if (!mounted) {
    why = (from->mounted ? to->name : from->name) + " isn't mounted, so it can't be used yet.";
  } else if (!fits) {
    why = "Doesn't fit: " + from->name + " has " + from->used_words + " on it, " + to->name + " has " + to->free_words + " free.";
  } else {
    why = "Fits: " + from->used_words + " onto " + to->free_words + " free.";
  }
  text(w, "dr_keep_fit", why, "secondary");
  text(w, "dr_keep_what",
       "Everything on " + from->name + " is copied to " + to->name +
           ", then changes are copied every 15 minutes while the server is on. Files deleted or saved over on " +
           from->name + " stay in the copy's " + (mac ? "Trash" : "Recycle Bin") + " for 30 days. If " + from->name +
           " stops working, the copy has everything up to its last check.",
       "secondary");
  button(w, "dr_keep_go", "Start backing up", !idle || !mounted || !fits, "primary",
         "Back up " + from->name + " onto " + to->name);
}

// Share and Combine: the drives to use, each picked with a switch.
void disk_toggles(writer& w, const drives_listing& l, const drives_state& d, bool idle, bool erasing) {
  for (const disk_row& k : l.disks) {
    const std::string id = row_hash("dk", k.id);
    row(w, id, k.name, erasing && !k.refused.empty() ? k.facts + "\nCan't be erased: " + k.refused : k.facts);
    const bool on = std::find(d.picked.begin(), d.picked.end(), k.id) != d.picked.end();
    toggle(w, id + "_pick", k.name, on, !idle);
    end_row(w);
  }
}

void drives_rows(writer& w, const view& s, drives_state& d, bool busy, const std::string& me) {
  const bool idle = !busy;
  const bool mac = me == "this Mac";
  if (s.drives) {
    const bool running = s.host && s.host->running;
    for (const copy_row& c : s.drives->copies) {
      const std::string id = row_hash("cp", c.label);
      row(w, id, c.label + " \xE2\x86\x92 " + c.to_name, copy_detail(c, running, mac));
      button(w, id + "_stop", "Stop backing up", !idle, "plain",
             "Stop backing up " + c.label + ". What is on " + c.to_name + " stays there.");
      end_row(w);
    }
    for (const set_row& set : s.drives->sets) {
      const std::string id = row_hash("ds", set.id);
      row(w, id, set.name, set.line);
      if (set.can_take_a_drive() && d.replacing != set.id) {
        button(w, id + "_replace", "Replace a drive\xE2\x80\xA6", !idle, "plain", "Replace the lost drive in " + set.name);
      }
      end_row(w);
      if (d.replacing != set.id) continue;
      std::vector<const disk_row*> candidates;
      for (const disk_row& k : s.drives->disks) {
        if (!k.refused.empty()) continue;
        if (std::find(set.members.begin(), set.members.end(), k.id) != set.members.end()) continue;
        candidates.push_back(&k);
      }
      if (candidates.empty()) {
        row(w, "dr_rep_none", "A drive to take its place",
            "Connect a drive at least as big as the others, then choose Check again.");
        button(w, "dr_check", "Check again", !idle);
        end_row(w);
      } else {
        row(w, "dr_rep", "A drive to take its place", "Everything on it is erased, and the mirror rebuilds onto it.");
        std::vector<option> opts{{"", "Choose\xE2\x80\xA6"}};
        for (const disk_row* k : candidates) opts.push_back({k->id, k->name});
        choice(w, "dr_rep_pick", "New drive", opts, d.replace_with, !idle);
        end_row(w);
        for (const disk_row* k : candidates) {
          if (k->id != d.replace_with) continue;
          row(w, "dr_rep_disk", k->name, k->facts);
          field(w, "dr_rep_typed", "Type " + k->name + " to erase it", d.replace_typed,
                "Type \xE2\x80\x9C" + k->name + "\xE2\x80\x9D to erase it");
          end_row(w);
        }
      }
      stack(w, "dr_rep_buttons", 8, "horizontal");
      button(w, "dr_rep_cancel", "Cancel", !idle);
      button(w, "dr_rep_go", "Erase and replace", !idle, "destructive", "Erase the new drive and rebuild " + set.name + " onto it");
      end(w);
    }
  }
  if (!d.open) {
    row(w, "drives", "Drives for your server", "Back up a drive onto another, share more drives, or combine them.");
    sym_button(w, "dr_open", "Set up drives\xE2\x80\xA6", "drive", !idle, "plain", "Choose drives on " + me + " for the server");
    end_row(w);
  } else if (s.drives) {
    const drives_listing& l = *s.drives;
    if (!l.error.empty()) {
      // The listing failed: say so once, not also "no drives".
      row(w, "dr_error", "Couldn't list the drives", l.error);
      button(w, "dr_check", "Check again", !idle);
      end_row(w);
    } else if (l.disks.empty()) {
      row(w, "dr_none", "No other drives", "No drives besides " + me + "'s own. Connect the drives and choose Check again.");
      button(w, "dr_check", "Check again", !idle);
      end_row(w);
    } else if (d.purpose.empty()) {
      purpose_cards(w, idle);
    } else if (d.purpose == "copy") {
      text(w, "dr_purpose_t", "Back up a drive", "heading");
      backup_rows(w, l, d, idle, mac);
    } else if (d.purpose == "share") {
      text(w, "dr_purpose_t", "Share drives as they are", "heading");
      disk_toggles(w, l, d, idle, false);
      bool offered = false;
      if (s.choices) {
        for (const drive_option& o : s.choices->options) offered |= o.choice == "separate" && o.offered;
      }
      row(w, "dr_share_row", "Share the drives picked", "Nothing is erased. Each drive becomes its own folder for your phone.");
      button(w, "dr_share", "Share", !idle || d.picked.empty() || !offered, "primary", "Share each picked drive as it is");
      end_row(w);
    } else {
      text(w, "dr_purpose_t", "Combine drives", "heading");
      disk_toggles(w, l, d, idle, true);
      if (!d.picked.empty() && s.choices) {
        text(w, "dr_not_backup", s.choices->not_a_backup, "secondary");
        stack(w, "dr_options", 8, "horizontal");
        for (const drive_option& o : s.choices->options) {
          if (!o.erases()) continue;  // Separate is Share drives as they are
          const std::string id = "dropt_" + o.choice;
          stack(w, id + "_card", 6, "vertical", "card");
          text(w, id + "_t", o.title + (d.choice == o.choice ? " \xC2\xB7 chosen" : ""), "heading");
          if (o.recommended) text(w, id + "_rec", "For photos", "caption");
          if (o.warning) text(w, id + "_warn", "Risky", "caption");
          if (o.offered) {
            text(w, id + "_space", o.space_words, "secondary");
            text(w, id + "_dead", "If one dies: " + o.dead_words, "secondary");
            text(w, id + "_speed", o.speed_words, "secondary");
          } else {
            text(w, id + "_why", o.why_not, "secondary");
          }
          button(w, id, "Choose " + o.title, !o.offered || !idle, d.choice == o.choice ? "primary" : "plain",
                 o.offered ? o.title : o.title + ", not available: " + o.why_not);
          end(w);
        }
        end(w);
      }
      const drive_option* chosen = nullptr;
      if (!d.picked.empty() && s.choices) {
        for (const drive_option& o : s.choices->options) {
          if (o.choice == d.choice && o.offered && o.erases()) chosen = &o;
        }
      }
      if (chosen) {
        std::vector<std::string> refused;
        for (const std::string& id : d.picked) {
          for (const disk_row& k : l.disks) {
            if (k.id == id && !k.refused.empty()) refused.push_back(k.name + " can't be erased: " + k.refused);
          }
        }
        row(w, "dr_label_row", "Name of the combined drive", "1 to 27 letters, digits, spaces, - or _. It is shared under this name.");
        field(w, "dr_label", "Name of the combined drive", d.label, "Photos");
        end_row(w);
        for (const std::string& pid : d.picked) {
          for (const disk_row& k : l.disks) {
            if (k.id != pid) continue;
            const std::string id = row_hash("dt", k.id);
            row(w, id + "_row", k.name, k.facts);
            field(w, id, "Type " + k.name + " to erase it", typed_for(d, k.id),
                  "Type \xE2\x80\x9C" + k.name + "\xE2\x80\x9D to erase it");
            end_row(w);
          }
        }
        row(w, "dr_combine_row", chosen->title + ": erase and combine",
            refused.empty() ? "Everything on these drives is erased. " + std::string(mac ? "macOS" : "Windows") +
                                  " asks for an administrator once."
                            : joined(refused, "\n"));
        button(w, "dr_combine", "Erase and combine", !idle || !refused.empty(), "destructive",
               "Erase the picked drives and combine them");
        end_row(w);
      }
    }
    stack(w, "dr_close_row", 8, "horizontal");
    if (!d.purpose.empty()) button(w, "dr_back", "Back", !idle, "plain", "Back to what the drives are for");
    button(w, "dr_close", "Close", !idle, "plain", "Close the drives step");
    end(w);
  } else if (idle) {
    row(w, "dr_unlisted", "Couldn't list the drives", "The drives on " + me + " couldn't be listed.");
    button(w, "dr_check", "Check again");
    end_row(w);
  }
  // "Made "Photos" (mirror, 2 TB); shared as "Photos"." once a run this card asked for ends.
  if (!d.asked.empty() && idle && s.error.empty() && !s.host_said.empty()) text(w, "dr_outcome", s.host_said, "secondary");
}

const std::vector<std::pair<const char*, const char*>>& user_roles() {
  static const std::vector<std::pair<const char*, const char*>> r{
      {"view", "Can view files"}, {"change", "Can change files"}, {"admin", "Admin"}};
  return r;
}

std::string role_label(const std::string& role) {
  for (const auto& [v, l] : user_roles()) {
    if (role == v) return l;
  }
  return "Can view files";
}

// This computer -> Users (PhoneUsersView.swift as it stood on 2026-11-14): who
// may open this computer's shared folders from other computers at home, and
// with what role. Admin unlock first (the server passphrase); a password is
// typed in a secure field, handed on once and forgotten.
void users_rows(writer& w, const view& s, users_state& u, bool busy, const std::string& me, const std::string& Me,
                const std::function<std::string(const char*)>& sid) {
  const bool locked = s.nas_passphrase == "set" && s.unlocked_s == 0;
  row(w, "users", "File sharing at home",
      "People who can open your shared folders from other computers at home, with their own name and password. For your home network only: MediaViewer never opens it on your router.");
  if (!locked && !u.adding) sym_button(w, "us_add_open", "Add user\xE2\x80\xA6", "plus", busy, "plain", "Add a user");
  end_row(w);
  if (locked) {
    row(w, "us_unlock_row", "Unlock as admin",
        "Enter the server passphrase to add or change users. " + Me + " keeps the key for 10 minutes and never the passphrase.");
    secure(w, sid("us_unlock"), "Server passphrase");
    button(w, "us_unlock_go", "Unlock", busy, "primary");
    end_row(w);
  } else {
    for (const user_row& x : s.users ? *s.users : std::vector<user_row>{}) {
      const std::string id = row_hash("us", x.name);
      std::string detail = role_label(x.role);
      if (!x.every_folder && !x.folders.empty()) detail += " \xC2\xB7 " + joined(x.folders, ", ");
      if (!x.applied) detail += " \xC2\xB7 Waiting for " + me + "'s administrator";
      row(w, id, x.name, detail);
      std::vector<option> opts;
      for (const auto& [v, l] : user_roles()) opts.push_back({v, l});
      choice(w, id + "_role", "Role for " + x.name, opts, x.role, busy);
      button(w, id + "_remove", "Remove", busy, "plain", "Remove " + x.name);
      end_row(w);
    }
    if (u.adding) {
      stack(w, "us_add", 8, "vertical");  // inside the Users card
      text(w, "us_name_note", "Name: lowercase letters and digits, starting with a letter. Their sign-in from other computers.",
           "secondary");
      field(w, "us_name", "Name", u.name, "anna");
      std::vector<option> opts;
      for (const auto& [v, l] : user_roles()) opts.push_back({v, l});
      choice(w, "us_role", "Role", opts, u.role);
      text(w, "us_pass_note", "Password: at least 8 characters. Nothing on " + me + " keeps it.", "secondary");
      secure(w, sid("us_pass"), "Password");
      secure(w, sid("us_pass2"), "Again");
      stack(w, "us_add_buttons", 8, "horizontal");
      button(w, "us_add_cancel", "Cancel");
      button(w, "us_add_go", "Add", busy, "primary", "Add the user; " + me + " asks for its administrator");
      end(w);
      end(w);
    }
    bool waiting = false;
    for (const user_row& x : s.users ? *s.users : std::vector<user_row>{}) waiting = waiting || !x.applied;
    if (waiting) {
      row(w, "us_waiting", "Waiting for " + me + "'s administrator",
          Me + " asks for an administrator to make these accounts and share the folders.");
      button(w, "us_apply", "Finish\xE2\x80\xA6", busy, "primary", "Finish with " + me + "'s administrator");
      end_row(w);
    }
  }
  for (const std::string& a : s.share_addresses) {
    const std::string id = row_hash("sa", a);
    row(w, id, a, "");
    w.begin_object().key("type").string("button").key("id").string(id + "_copy").key("label").string("Copy");
    w.key("style").string("plain").key("copy").string(a).key("help").string("Copy " + a).end_object();
    end_row(w);
  }
}

}  // namespace

std::string screen::row_id(const char* prefix, const std::string& of) { return row_hash(prefix, of); }

bool valid_user_name(std::string_view name) {
  static const char* const reserved[] = {"admin", "administrator", "administrators", "guest", "guests", "root",
                                         "nobody", "daemon", "everyone", "system", "users", "user", "wheel",
                                         "staff", "operator"};
  if (name.empty() || name.size() > 20 || name[0] < 'a' || name[0] > 'z' || name.back() == '.') return false;
  for (const char* r : reserved) {
    if (name == r) return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

bool good_drive_label(std::string_view label) {
  if (label.empty() || label.size() > 27 || label.front() == ' ' || label.back() == ' ') return false;
  return std::all_of(label.begin(), label.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == ' ' || c == '-' || c == '_';
  });
}

bool drive_names_match(const std::vector<std::string>& typed, const std::vector<std::string>& names) {
  if (names.empty() || typed.size() != names.size()) return false;
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (names[i].empty() || trim(typed[i]) != names[i]) return false;
  }
  return true;
}

std::vector<std::string> screen::take_queued() {
  std::vector<std::string> out;
  out.swap(queued_);
  return out;
}

// ---- words ---------------------------------------------------------------------------------

std::string screen::share_label(std::string_view path) {
  std::vector<std::string> parts;
  std::string cur;
  for (char c : path) {
    if (c == '/' || c == '\\') {  // a Windows server's path too: G:\FamilyNas\Backup
      if (!cur.empty()) parts.push_back(cur);
      cur.clear();
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) parts.push_back(cur);
  if (parts.size() >= 2 && parts[0].rfind("volume", 0) == 0 && parts[0].size() > 6 &&
      parts[0].find_first_not_of("0123456789", 6) == std::string::npos) {
    return parts[1];  // a Synology's share is the folder right under /volumeN
  }
  return parts.empty() ? std::string() : parts.back();
}

std::string screen::gigabytes(std::int64_t bytes) {
  const double gb = static_cast<double>(bytes) / 1e9;
  if (gb >= 10) return std::to_string(static_cast<long long>(std::llround(gb)));
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.2f", gb);
  std::string t = buf;
  while (!t.empty() && t.back() == '0') t.pop_back();
  if (!t.empty() && t.back() == '.') t.pop_back();
  return t.empty() ? std::string("0") : t;
}

std::int64_t screen::bytes(std::string_view gigabytes_text) {
  std::string t = trim(gigabytes_text);
  std::replace(t.begin(), t.end(), ',', '.');
  if (t.empty() || t.find_first_not_of("0123456789.") != std::string::npos ||
      std::count(t.begin(), t.end(), '.') > 1 || t == ".") {
    return -1;
  }
  const double v = std::strtod(t.c_str(), nullptr);
  if (!(v >= 0) || v >= 1e6) return -1;
  return static_cast<std::int64_t>(std::llround(v * 1e9));
}

std::string screen::duration_text(std::int64_t seconds) {
  if (seconds == 3600) return "1 hour";
  if (seconds == 86400) return "24 hours";
  if (seconds > 0 && seconds % 86400 == 0) return std::to_string(seconds / 86400) + " days";
  if (seconds > 0 && seconds % 3600 == 0) return std::to_string(seconds / 3600) + " hours";
  return std::to_string(std::max<std::int64_t>(1, seconds / 60)) + " minutes";
}

std::string screen::relative(std::int64_t then, std::int64_t now) {
  const std::int64_t d = then - now, a = d < 0 ? -d : d;
  if (a < 60) return d < 0 ? "just now" : "in a moment";
  std::string amount;
  if (a < 3600) {
    const std::int64_t m = a / 60;
    amount = std::to_string(m) + (m == 1 ? " minute" : " minutes");
  } else if (a < 86400) {
    const std::int64_t h = a / 3600;
    amount = std::to_string(h) + (h == 1 ? " hour" : " hours");
  } else {
    const std::int64_t days = a / 86400;
    if (days == 1) return d < 0 ? "yesterday" : "tomorrow";
    amount = std::to_string(days) + " days";
  }
  return d < 0 ? amount + " ago" : "in " + amount;
}

const char* screen::here() const noexcept {
  switch (computer_) {
    case computer::mac: return "this Mac";
    case computer::pc: return "this PC";
    default: return "this computer";
  }
}
const char* screen::Here() const noexcept {
  switch (computer_) {
    case computer::mac: return "This Mac";
    case computer::pc: return "This PC";
    default: return "This computer";
  }
}

// ---- the tree -------------------------------------------------------------------------------

std::string screen::build(std::string_view state_json, std::int64_t now) {
  const view s = parse(state_json);
  const std::string me = here(), Me = Here();
  const bool busy = !s.busy.empty();
  busy_ = busy;
  claimed_ = s.claimed;
  grants_ = s.has("passphrase");
  qr_ = s.qr;
  asking_key_ = s.asking_key;
  relay_now_ = s.relay;
  // A refused action asked for the passphrase: the field stays until an unlock lands.
  if (s.error == "needs_unlock" && last_error_ != "needs_unlock") unlock_wanted_ = true;
  last_error_ = s.error;
  if (s.unlocked_s > 0 && unlock_wanted_) {
    unlock_wanted_ = false;
    unlock_with_.clear();
  }
  // The addresses start as the link's, once; then they are what was typed.
  if (!seeded_local_ && !s.local.empty()) {
    if (local_.empty()) local_ = s.local;
    seeded_local_ = true;
  }
  if (!seeded_public_ && !s.public_name.empty()) {
    if (public_.empty()) public_ = s.public_name;
    seeded_public_ = true;
  }
  phone_keys_.clear();
  phone_ends_.clear();
  person_names_.clear();
  for (const person_row& x : s.people) person_names_.push_back(x.name);
  server_here_ = s.host && s.host->set_up;
  if (!(server_here_ && s.claimed)) duck_change_ = false;
  phone_limited_.clear();
  phone_backup_.clear();
  for (const phone_row& p : s.phones) {
    phone_keys_.push_back(p.key);
    phone_ends_.push_back(p.limited ? p.expires : 0);
    phone_limited_.push_back(p.limited);
    phone_backup_.push_back(p.backup);
  }
  disk_ids_.clear();
  disk_names_.clear();
  copy_labels_.clear();
  set_ids_.clear();
  set_names_.clear();
  set_members_.clear();
  offered_.clear();
  user_names_.clear();
  user_roles_.clear();
  user_folders_.clear();
  if (s.drives) {
    for (const disk_row& k : s.drives->disks) {
      disk_ids_.push_back(k.id);
      disk_names_.push_back(k.name);
    }
    for (const copy_row& c : s.drives->copies) copy_labels_.push_back(c.label);
    for (const set_row& r : s.drives->sets) {
      set_ids_.push_back(r.id);
      set_names_.push_back(r.name);
      set_members_.push_back(r.members);
    }
    // A drive no longer listed is no longer picked.
    std::erase_if(drives_.picked, [&](const std::string& id) {
      return std::find(disk_ids_.begin(), disk_ids_.end(), id) == disk_ids_.end();
    });
  }
  if (s.choices) {
    for (const drive_option& o : s.choices->options) {
      if (o.offered) offered_.push_back(o.choice);
    }
  }
  if (s.users) {
    for (const user_row& u : *s.users) {
      user_names_.push_back(u.name);
      user_roles_.push_back(u.role);
      user_folders_.push_back(u.every_folder ? std::vector<std::string>{} : u.folders);
    }
  }
  folder_ids_.clear();
  folder_backup_.clear();
  folder_limit_.clear();
  folder_reserve_.clear();
  for (const folder_row& f : s.folders) {
    folder_ids_.push_back(f.id);
    folder_backup_.push_back(f.backup);
    folder_limit_.push_back(f.limit);
    folder_reserve_.push_back(f.reserve);
  }

  // A secure field's id carries a generation: when what was typed is sent or
  // forgotten here, the host draws a new, empty field instead of keeping dots
  // that no longer stand for anything.
  const auto sid = [this](const char* base) { return std::string(base) + "." + std::to_string(secret_gen_); };

  writer w;
  w.begin_object().key("type").string("stack").key("id").string("root").key("axis").string("vertical");
  w.key("spacing").integer(12).key("align").string("fill").key("children").begin_array();

  if (s.secondary) {
    text(w, "note", "Set up in the first MediaViewer window.", "secondary");
    end(w);
    return w.take();
  }
  if (s.starting) {
    text(w, "note", "Starting\xE2\x80\xA6", "secondary");
    end(w);
    return w.take();
  }
  if (!s.driftwire) {
    text(w, "note", "This copy of MediaViewer can't keep phone keys.", "secondary");
    end(w);
    return w.take();
  }

  // What is under way, as one line.
  std::string busy_text;
  if (s.busy == "claim") busy_text = "Claiming the service";
  else if (s.busy == "pair") busy_text = "Asking your server for a code";
  else if (s.busy == "refresh") busy_text = "Checking your server";
  else if (s.busy == "revoke") busy_text = "Removing the phone";
  else if (s.busy == "set_computer") busy_text = "Marking it as a computer";
  else if (s.busy == "add_folder" || s.busy == "remove_folder") busy_text = "Changing the shared folders";
  else if (s.busy == "set_addresses") busy_text = "Checking the address";
  else if (s.busy == "folder") busy_text = "Setting up the folder";
  else if (s.busy == "takeover_ask" || s.busy == "takeover_allow" || s.busy == "takeover_restart")
    busy_text = "Updating the library";
  else if (s.busy == "unlock") busy_text = "Unlocking";
  else if (s.busy == "set_passphrase") busy_text = "Setting the passphrase";
  else if (s.busy == "grant") busy_text = "Changing the phone's access";
  else if (s.busy == "phone_lock") busy_text = "Changing the phones' lock";
  else if (s.busy == "host_start") busy_text = "Starting the server";
  else if (s.busy == "host_convert" || s.busy == "host_tidy_mac") busy_text = "Changing the server's setting";
  else if (s.busy == "host_stop") busy_text = "Stopping the server";
  else if (s.busy == "host_name") busy_text = "Naming it on DuckDNS";
  else if (s.busy == "host_vpn") busy_text = "Changing the VPN";
  else if (s.busy == "host_vpn_line" || s.busy == "nas_vpn") busy_text = "Changing the VPN";
  else if (s.busy == "user_set" || s.busy == "user_remove" || s.busy == "users_apply")
    busy_text = s.host_step == "users" ? "Waiting for " + me + "'s administrator" : std::string("Changing the users");
  else if (s.busy == "host_drives") busy_text = "Reading the drives";
  else if (s.busy == "host_drives_choices") busy_text = "Working out the choices";
  else if (s.busy == "host_drives_combine") busy_text = "Combining the drives. Allow it in the administrator prompt.";
  else if (s.busy == "host_drives_replace") busy_text = "Replacing the drive. Allow it in the administrator prompt.";
  else if (s.busy == "host_drives_copy") busy_text = "Setting up the copy";
  else if (s.busy == "host_drives_copy_stop") busy_text = "Stopping the copy";
  else if (s.busy == "host_setup") {
    if (s.host_step == "share") busy_text = "Sharing the folders";
    else if (s.host_step == "name") busy_text = "Naming it on DuckDNS";
    else if (s.host_step == "start") busy_text = "Starting the server";
    else if (s.host_step == "claim") busy_text = "Claiming it";
    else busy_text = "Setting up " + me;
  }
  if (!busy_text.empty()) progress(w, "busy", busy_text, -1);

  // This computer is the server: its state, and Start or Stop.
  const bool host_here = s.host && s.host->set_up;
  // A claimed library is drawn in sections, each a heading with a glyph and a card.
  const bool sections = s.claimed && !s.folder.empty();
  const auto host_rows = [&] {
    const host_row& h = *s.host;
    std::string line;
    if (!h.running) {
      line = h.at_login ? "Not running. It starts when you log in; Start runs it now."
                        : "Not running, and not set to start at login. Start runs it and keeps it starting at login.";
    } else {
      line = h.paused ? "Running, hosting off" : "Running";
      if (!h.paused) {
        line += h.service_port > 0 ? " \xC2\xB7 port " + std::to_string(h.service_port) : " \xC2\xB7 not listening yet";
      }
      if (!h.duckdns.empty()) line += " \xC2\xB7 " + h.duckdns + ".duckdns.org";
      if (h.offline > 0) {
        line += h.offline == 1 ? std::string(" \xC2\xB7 1 drive not connected")
                               : " \xC2\xB7 " + std::to_string(h.offline) + " drives not connected";
      }
    }
    row(w, "host", h.name.empty() ? Me + " is your server" : Me + " is your server \xC2\xB7 " + h.name, line);
    if (!h.running) button(w, "host_start", "Start", busy, "plain", "Start the server on " + me);
    else button(w, "host_stop", "Stop", busy, "plain", "Stop the server on " + me + " and don't start it at login");
    end_row(w);
    if (h.running) host_usage_rows(w, h, h.name.empty() ? Me : h.name);
    // Clips the phone can't play, converted on this computer's graphics hardware as it plays them.
    {
      std::string detail;
      if (!h.convert_on) {
        detail = "Off. Your phone offers the download for clips it can't play.";
      } else if (!h.running || h.paused) {
        detail = "AVI, MKV, MPG and other clips your phone can't play are converted on " + me +
                 "'s graphics hardware while it hosts.";
      } else if (h.convert_available) {
        detail = "Converted on " + me + "'s graphics hardware (" + h.convert_encoder + ") as your phone plays them: AVI, MKV, MPG and more.";
        if (h.convert_busy) detail += " Converting now.";
      } else if (h.convert_helper) {
        detail = Me + " has no hardware video encoder, so your phone offers the download for these clips instead.";
      } else {
        detail = "Waiting for " + me + "'s server to find its video encoder.";
      }
      row(w, "host_convert_row", "Clips your phone can't play", detail);
      toggle(w, "host_convert", "Convert them for your phone", h.convert_on, busy);
      end_row(w);
    }
    // The .DS_Store files a Mac's Finder leaves in every shared folder it opens.
    {
      std::string detail;
      if (!h.tidy_mac) {
        detail = "Off. A Mac that opens the shared folders leaves a .DS_Store file in each one.";
      } else if (!h.running || h.paused) {
        detail = "The .DS_Store files a Mac leaves in the shared folders are removed while " + me + " hosts.";
      } else if (h.tidy_removed > 0) {
        detail = "Removed every 10 minutes: " + std::to_string(h.tidy_removed) + " so far.";
      } else {
        detail = "Removed every 10 minutes. None found yet.";
      }
      row(w, "host_tidy_mac_row", "Mac .DS_Store files", detail);
      toggle(w, "host_tidy_mac", "Remove them from the shared folders", h.tidy_mac, busy);
      end_row(w);
    }
  };
  // Its DuckDNS name, changed after setup (setup's form is gone once it is claimed).
  bool duck_error_drawn = false;  // DuckDNS's refusal, drawn by the name: not again at the foot
  const auto duck_rows = [&] {
    const host_row& h = *s.host;
    {
      row(w, "duck_now", "DuckDNS name",
          h.duckdns.empty() ? "None: phones reach " + me + " at home only. Free at duckdns.org."
                            : h.duckdns + ".duckdns.org: how your phone finds " + me + " away from home.");
      if (!duck_change_) button(w, "duck_change", h.duckdns.empty() ? "Add\xE2\x80\xA6" : "Change\xE2\x80\xA6", busy, "plain",
                                "Set the DuckDNS name of " + me);
      end_row(w);
      if (duck_change_) {
        field(w, "duck_name", "DuckDNS name", duck_name_, "home.duckdns.org", busy);
        text(w, "duck_token_note", "DuckDNS token: from your duckdns.org page. Kept by the server on " + me + ", never shown again.",
             "secondary");
        secure(w, sid("duck_token"), "DuckDNS token");
        stack(w, "duck_buttons", 8, "horizontal");
        button(w, "duck_save", "Save", busy, "primary", "Save the DuckDNS name");
        button(w, "duck_cancel", "Cancel", false, "plain", "Don't change the DuckDNS name");
        end(w);
      }
      // Why it wasn't saved, here by the name rather than at the foot of the card.
      std::string said = duck_note_;
      if (said.empty() && s.error == "host_name") {
        said = s.host_said.empty() ? "DuckDNS didn't take the name." : "DuckDNS: " + s.host_said;
        duck_error_drawn = true;
      }
      if (!said.empty()) text(w, "duck_error", said, "secondary");
    }
  };
  // Users of this computer's LAN share (self-host-users-smb.md §8): once it is claimed.
  const auto here_users_rows = [&] {
    if (!users_.refreshed) {
      users_.refreshed = true;
      queued_.push_back(R"({"do":"users_refresh"})");
    }
    users_rows(w, s, users_, busy, me, Me, sid);
  };
  // The VPN through this computer or the server is the VPN add-on's
  // (docs/plans/vpn-addon.md, owner 2026-11-19): one line says where.
  const auto vpn_rows = [&] {
    row(w, "vpn", "VPN",
        "Use " + (host_here ? me : std::string("your server")) +
            " as your laptop's VPN in Settings \xE2\x86\x92 Add-ons \xE2\x86\x92 VPN.");
    end_row(w);
  };
  if (host_here && !sections) {
    host_rows();
    if (s.claimed) duck_rows();
    vpn_rows();
    drives_rows(w, s, drives_, busy, me);
    if (s.claimed && s.users && !s.users->empty()) here_users_rows();
  }

  const auto search_rows = [&] {
    std::string detail;
    if (!s.local_search || !s.catalogue) {
      detail = "Your phone searches file names and tags. Install Local search and index this library for words, faces, places and sounds.";
    } else if (s.catalogue->running) {
      detail = s.catalogue->phase == "sending" ? "Sending to your server" : "Building the catalogue";
    } else {
      const std::string& e = s.catalogue->error;
      if (e == "unreachable") detail = "Couldn't reach that folder. It will need to be mounted.";
      else if (e == "other_library") detail = "That folder holds another library's catalogue.";
      else if (e == "no_space") detail = "Not enough space on the share.";
      else if (e == "no_index") detail = "Nothing is indexed yet. Your phone searches file names and tags until it is.";
      else if (e == "no_folders") detail = "None of your search folders are on that server.";
      else if (e == "no_key_store") detail = "This copy of MediaViewer can't keep a signing key, so it can't publish.";
      else if (e == "failed") detail = "The catalogue could not be built.";
      else if (e == "cancelled") detail = "Stopped.";
      else if (s.catalogue->published <= 0) detail = "Smart search starts once the catalogue is published.";
      else
        detail = "Smart search is on. Published " + relative(s.catalogue->published, now) + " \xC2\xB7 " +
                 with_commas(s.catalogue->assets) + " files";
    }
    row(w, "search", "Search on your phone", detail);
    if (!s.local_search) {
      text(w, "search_get", "Local search is in Settings \xE2\x86\x92 Add-ons.", "caption");
    } else if (!(s.catalogue && s.catalogue->running)) {
      button(w, "publish", "Publish now", busy);
    }
    end_row(w);
    if (s.catalogue && s.catalogue->running) {
      stack(w, "publishing", 8, "horizontal");
      progress(w, "publish_progress", s.catalogue->phase == "sending" ? "Sending to your server" : "Building the catalogue",
               std::clamp(s.catalogue->fraction, 0.0, 1.0));
      button(w, "publish_cancel", "Cancel", false, "plain", "Stop publishing");
      end(w);
    }
  };

  const auto public_rows = [&](bool claimed_now) {
    if (claimed_now) {
      row(w, "public_row", "Address from outside",
          "A name and port that reach your server from the internet, if your router forwards one. Empty: home only, or the relay.");
      end_row(w);
    }
    field(w, "public", "Address from outside", public_, "photos.example.com:7878", busy && claimed_now);
    std::string warn;
    if (s.warning == "private") warn = "This name points to a private address, so your phone can't reach it from outside.";
    else if (s.warning == "carrier")
      warn = "This name points to a carrier-grade address, so a forwarded port won't work. Ask your provider for a public address.";
    else if (s.warning == "unresolved") warn = "This name doesn't resolve yet.";
    if (!warn.empty()) text(w, "warning", warn, "secondary");
  };

  const auto claim_rows = [&] {
    stack(w, "claim_box", 8);
    row(w, "claim", "Service on your server",
        "Claim it from your server's own network, once. " + std::string(me == "this Mac" ? "Your Mac" : "This computer") +
            " writes a one-time token to the share to prove it can.");
    button(w, "claim_go", "Claim", busy, "primary", "Claim the service");
    end_row(w);
    field(w, "local", "Address on your network", local_, "server.local:7878");
    public_rows(false);
    text(w, "pass_t",
         "Server passphrase: the one you set on the server with driftwire serve init. If it has none, choose one here: enter it twice, at least 10 characters.",
         "secondary");
    secure(w, sid("pass"), "Server passphrase");
    secure(w, sid("pass_again"), "Again, to choose it", "Leave empty when the server already has one");
    end(w);
  };

  const auto passphrase_rows = [&] {
    std::string detail;
    if (s.nas_passphrase == "set") {
      detail = s.unlocked_s > 0 ? "Unlocked \xC2\xB7 " + std::to_string(std::max<std::int64_t>(1, (s.unlocked_s + 59) / 60)) + " min"
                                : "Locked";
    } else if (s.nas_passphrase == "none") {
      detail = "None. Choose one so nobody else on your network can claim or change this service.";
    } else if (s.nas_passphrase == "broken") {
      detail = "Your server can't read it. Reset it on the server with driftwire serve passphrase reset.";
    } else {
      detail = "Update the service on your server to use this.";
    }
    row(w, "passphrase", "Server passphrase", detail);
    if (s.nas_passphrase == "set" && s.unlocked_s > 0) {
      sym_button(w, "lock", "Lock", "lock", busy, "plain", "Lock: forget the server's key on " + me);
    } else if (s.nas_passphrase == "set" && !unlock_wanted_) {
      button(w, "unlock_open", "Unlock\xE2\x80\xA6", busy, "plain", "Unlock with the server passphrase");
    }
    if (s.nas_passphrase == "set" || s.nas_passphrase == "none") {
      button(w, "change_open", s.nas_passphrase == "set" ? "Change\xE2\x80\xA6" : "Choose\xE2\x80\xA6", busy, "plain",
             s.nas_passphrase == "set" ? "Change the server passphrase" : "Choose a server passphrase");
    }
    end_row(w);
    if (changing_) {
      stack(w, "change_box", 8);
      text(w, "change_note", "At least 10 characters. Nothing on " + me + " keeps it.", "secondary");
      secure(w, sid("new_pass"), "New passphrase");
      secure(w, sid("new_pass_again"), "Again");
      stack(w, "change_buttons", 8, "horizontal");
      button(w, "change_cancel", "Cancel");
      button(w, "change_set", "Set passphrase", busy, "primary");
      end(w);
      end(w);
    }
    if (unlock_wanted_ && s.nas_passphrase == "set") {
      row(w, "unlock", "Unlock",
          "Enter the server passphrase, then do that again. " + Me + " keeps the key for 10 minutes and never the passphrase.");
      secure(w, sid("unlock_pass"), "Server passphrase");
      button(w, "unlock_go", "Unlock", busy, "primary");
      button(w, "unlock_cancel", "Cancel", false, "plain", "Cancel the unlock");
      end_row(w);
    }
  };

  const auto code_rows = [&] {
    if (s.qr.empty()) {
      row(w, "add_phone", "Add a phone",
          s.added.empty() ? "One scan pairs a phone with " + me + " and your server." : "Added " + s.added.back() + ".");
      std::vector<option> opts{{"0", kUnlimited}};
      for (const auto& [label, secs] : durations()) opts.push_back({std::to_string(secs), label});
      choice(w, "code_for", "How long the phone may use this library", opts,
             s.has("passphrase") ? std::to_string(code_for_) : "0", !s.has("passphrase"));
      button(w, "pair", "Show code", busy, "primary");
      end_row(w);
      return;
    }
    stack(w, "code", 16, "horizontal");  // inside the Phones card
    w.begin_object().key("type").string("surface").key("id").string("qr_picture").key("surface").string(kQrSurface);
    w.key("width").integer(240).key("height").integer(240).key("label").string("Code for your phone to scan").end_object();
    stack(w, "code_words", 6);
    text(w, "code_title", "Scan with MediaViewer on your phone", "heading");
    if (s.qr_for_s > 0) {
      text(w, "code_guest", "Guest code \xC2\xB7 access for " + duration_text(s.qr_for_s) + " from when it is scanned", "body");
    }
    if (s.qr_lock) text(w, "code_lock", "The phone will ask for Face ID or its passcode before it pairs, and each time MediaViewer is opened.", "secondary");
    text(w, "code_check", "Your phone will show " + s.qr_library + " and this code. Check they match before you confirm.",
         "secondary");
    copyable(w, "code_fingerprint", s.qr_fingerprint, "mono", "Check code " + s.qr_fingerprint);
    const std::int64_t left = std::max<std::int64_t>(0, s.qr_expires - now);
    char good[48];
    std::snprintf(good, sizeof good, "Good for %lld:%02lld", static_cast<long long>(left / 60),
                  static_cast<long long>(left % 60));
    text(w, "code_left", good, "secondary");
    button(w, "pair_stop", "Cancel", false, "plain", "Cancel the code");
    // A desktop can open the same library's folders (the app's File → Connect
    // to a Server…, src/remote): the same code, pasted there.
    text(w, "code_desktop",
         "On another computer, choose File \xE2\x86\x92 Connect to a Server\xE2\x80\xA6 and paste this code's link.",
         "caption");
    w.begin_object().key("type").string("button").key("id").string("code_copy").key("label").string("Copy link");
    w.key("style").string("plain").key("copy").string(s.qr).key("help").string("Copy the code's link for another computer");
    w.end_object();
    end(w);
    end(w);
  };

  // People (§13): set a person's access once, and every phone and computer of theirs has it, in
  // the app and, at home, in Finder or Explorer.
  const auto people_rows = [&] {
    row(w, "people", "People",
        "Give someone's phone and computers the same access at once: add them, then choose them under "
        "Belongs to on each device.");
    if (!adding_person_) sym_button(w, "people_add_open", "Add person\xE2\x80\xA6", "plus", busy, "plain", "Add a person");
    end_row(w);
    for (const person_row& x : s.people) {
      const std::string id = row_hash("pe", x.name);
      std::size_t n = 0;
      for (const phone_row& p : s.phones) n += p.person == x.name ? 1 : 0;
      const std::string detail = n == 0 ? "No devices yet: choose " + x.name + " under Belongs to on a device below."
                                 : (n == 1 ? std::string("1 device") : std::to_string(n) + " devices") +
                                       " \xC2\xB7 the same access in the app and, at home, in Finder or Explorer";
      row(w, id, x.name, detail);
      choice(w, id + "_role", "What " + x.name + "'s devices can do",
             {{"view", "Can view files"}, {"change", "Can change files"}}, x.role, busy);
      button(w, id + "_remove", "Remove", busy, "plain", "Remove " + x.name + "; their devices keep their access");
      end_row(w);
    }
    if (adding_person_) {
      stack(w, "people_add", 8, "vertical");
      field(w, "pe_new_name", "Name", new_person_, "Tristan");
      choice(w, "pe_new_role", "What their devices can do", {{"view", "Can view files"}, {"change", "Can change files"}},
             new_person_role_);
      stack(w, "people_add_buttons", 8, "horizontal");
      button(w, "pe_new_cancel", "Cancel");
      button(w, "pe_new_go", "Add", busy || trim(new_person_).empty(), "primary", "Add this person");
      end(w);
      end(w);
    }
  };

  const auto phone_rows = [&] {
    people_rows();
    for (std::size_t i = 0; i < s.phones.size(); ++i) {
      const phone_row& p = s.phones[i];
      const std::string id = row_hash("ph", p.key);
      std::string lead = p.guest ? (p.backup ? "Guest \xC2\xB7 Backs up \xC2\xB7 " : "Guest \xC2\xB7 ")
                                 : (p.backup ? "" : "No backup \xC2\xB7 ");
      // A phone kept in the grants (limited) may have no end: it is there for its folders or
      // its backup switch. Only an end date makes it timed.
      const bool timed = p.limited && p.expires != 0;
      std::string detail;
      if (!timed) {
        detail = lead + "No time limit \xC2\xB7 Key " + short_key(p.key);
      } else if (p.expired || p.expires <= now) {
        detail = lead + "Expired " + relative(p.expires, now);
      } else {
        detail = lead + "Until " + weekday_clock(p.expires);
      }
      if (p.desktop) {
        // A computer is a user of the share at home in its own right (§12): its role is the share's.
        detail = std::string(p.backup ? "Computer \xC2\xB7 Can change files" : "Computer \xC2\xB7 Can view files") +
                 (p.share == "waiting" ? " \xC2\xB7 Its share at home waits for " + me + "'s administrator"
                  : p.share == "ready" ? " \xC2\xB7 Opens your shared folders at home with no sign-in"
                                       : std::string());
        if (timed) detail += p.expired || p.expires <= now ? " \xC2\xB7 Expired" : " \xC2\xB7 Until " + weekday_clock(p.expires);
      }
      if (!p.person.empty()) detail = p.person + "'s \xC2\xB7 " + (p.backup ? "Can change files" : "Can view files") + (p.desktop && p.share == "waiting" ? " \xC2\xB7 Its share at home waits for " + me + "'s administrator" : std::string());
      row(w, id, p.name, detail);
      // Extend offers only lengths that end later than the phone's end now.
      std::vector<option> opts{{"", timed ? "Extend\xE2\x80\xA6" : "Add a time limit\xE2\x80\xA6"}};
      for (const auto& [label, secs] : durations()) {
        if (!timed || now + secs > p.expires) opts.push_back({std::to_string(secs), std::string(label) + " from now"});
      }
      if (timed) opts.push_back({"unlimited", kUnlimited});
      choice(w, id + "_access", timed ? "Extend " + p.name + "'s access" : "Time limit for " + p.name, opts, "",
             busy || !s.has("passphrase"));
      if (!s.people.empty()) {
        std::vector<option> to{{"", "Nobody"}};
        for (const person_row& x : s.people) to.push_back({x.name, x.name});
        choice(w, id + "_person", "Who " + p.name + " belongs to", to, p.person, busy);
      }
      if (!p.person.empty()) {
        // Its person's role is its role: changed on the person's row.
      } else if (p.desktop) {
        choice(w, id + "_role", "What " + p.name + " can do",
               {{"view", "Can view files"}, {"change", "Can change files"}}, p.backup ? "change" : "view", busy);
      } else if (s.has("backup")) {
        toggle(w, id + "_backup", "Backs up", p.backup, busy);
      }
      if (!p.desktop && !p.guest && !p.limited) {
        // Paired before the service kept its computers (0.1.48): a Mac or PC listed here as a
        // phone gets no share login and cannot administer this server until it is marked.
        button(w, id + "_computer", "This is a computer", busy || !s.has("passphrase"), "plain",
               "Mark " + p.name + " as a computer: it gets its own share login at home and may administer this "
               "server behind your passphrase");
      }
      button(w, id + "_rename", "Rename\xE2\x80\xA6", busy, "plain", "Rename " + p.name);
      button(w, id + "_remove", "Remove", busy, "plain", "Remove " + p.name);
      end_row(w);
      if (renaming_ == p.key) {
        stack(w, id + "_name_box", 8, "horizontal");
        field(w, id + "_name", "Name", rename_text_, p.name);
        button(w, id + "_name_cancel", "Cancel");
        button(w, id + "_name_save", "Save name", busy || trim(rename_text_).empty(), "primary");
        end(w);
      }
    }
    // Computers whose own share account the elevated step has yet to make, change or remove.
    if (host_here) {
      std::size_t waiting = 0;
      for (const phone_row& p : s.phones) waiting += p.desktop && p.share == "waiting" ? 1 : 0;
      if (waiting > 0) {
        row(w, "ph_share_waiting", waiting == 1 ? "A computer's share waits for " + me + "'s administrator"
                                                : std::to_string(waiting) + " computers' shares wait for " + me + "'s administrator",
            "Each computer gets its own sign-in to your shared folders at home, so its Finder or Explorer opens them "
            "with nothing to type. " + Me + " asks " + me + "'s administrator once to make it. Never on your router.");
        button(w, "ph_share_apply", "Finish\xE2\x80\xA6", busy, "primary", "Finish with " + me + "'s administrator");
        end_row(w);
      } else if (s.shares_leaving > 0) {
        // A computer taken off the list is on no row: said here, or nothing would ask for the step
        // that takes its sign-in away.
        row(w, "ph_share_leaving", s.shares_leaving == 1 ? "A removed computer's sign-in is still on " + me
                                                         : std::to_string(s.shares_leaving) + " removed computers' sign-ins are still on " + me,
            "It can still open your shared folders at home until " + me + "'s administrator takes its sign-in away.");
        button(w, "ph_share_apply", "Finish\xE2\x80\xA6", busy, "primary", "Finish with " + me + "'s administrator");
        end_row(w);
      }
    }
    if (!s.reachable) text(w, "unreachable", "Couldn't reach your server. These are the phones it knew about last.", "secondary");
  };

  // Phones must lock the app (docs/plans/mobile.md §12): Face ID each time it is opened, and the
  // library's 6-digit PIN on a phone without Face ID or on an Apple TV. Turning it on asks for the
  // PIN; a lock turned on before PINs existed asks for one here. Without the lock a phone's owner
  // may still turn it on for themselves.
  const auto phone_lock_rows = [&] {
    if (!s.has("phone_lock")) return;
    std::string detail;
    if (!s.nas_phone_lock) {
      detail = "Phones ask for Face ID each time MediaViewer is opened. A phone without Face ID, and an Apple TV, ask for a 6-digit PIN you choose. Each phone's owner can still turn the lock on for themselves.";
    } else if (s.nas_phone_lock_pin) {
      detail = "Phones ask for Face ID each time MediaViewer is opened, or the library's PIN without it. Apple TVs ask for the PIN. Turning it off or changing the PIN needs the server passphrase.";
    } else {
      detail = "No PIN yet: phones without Face ID ask for their passcode, and Apple TVs can't open this library. Choose a PIN so they can.";
    }
    row(w, "phone_lock_row", "Require Face ID or a PIN", detail);
    toggle(w, "phone_lock", "Phones must lock MediaViewer", s.nas_phone_lock || choosing_pin_, busy);
    if (s.nas_phone_lock && !choosing_pin_) {
      button(w, "lock_pin_open", s.nas_phone_lock_pin ? "Change PIN\xE2\x80\xA6" : "Choose PIN\xE2\x80\xA6", busy,
             s.nas_phone_lock_pin ? "plain" : "primary",
             s.nas_phone_lock_pin ? "Change the library's PIN" : "Choose the library's PIN");
    }
    end_row(w);
    if (choosing_pin_) {
      stack(w, "lock_pin_box", 8);
      text(w, "lock_pin_note",
           "6 digits. Phones and Apple TVs learn it the next time they connect. Nothing keeps the PIN itself, so choose one you'll remember.",
           "secondary");
      secure(w, sid("lock_pin"), "PIN");
      secure(w, sid("lock_pin_again"), "Again");
      stack(w, "lock_pin_buttons", 8, "horizontal");
      button(w, "lock_pin_cancel", "Cancel");
      button(w, "lock_pin_set", s.nas_phone_lock ? "Set PIN" : "Require the lock", busy, "primary");
      end(w);
      end(w);
    }
  };

  const auto relay_rows = [&] {
    const bool available = s.has("relay");
    std::string detail;
    if (!available) detail = "Update the service on your server to reach it away from home without a forwarded port.";
    else if (s.relay.empty())
      detail = "Away from home without a forwarded port, phones need a relay you run yourself (driftwire-relay on your own server). There is no public one.";
    else
      detail = "Phones away from home go through " + s.relay +
               " when they can't reach your server directly. It passes sealed bytes only.";
    row(w, "relay", "Relay (your own server)", detail);
    if (!s.relay.empty()) button(w, "relay_remove", "Remove", busy, "plain", "Stop using the relay");
    button(w, "relay_open", s.relay.empty() ? "Set up\xE2\x80\xA6" : "Change\xE2\x80\xA6", busy || !available, "plain",
           s.relay.empty() ? "Set up your own relay" : "Change the relay");
    end_row(w);
    if (relay_editing_) {
      stack(w, "relay_box", 8);
      field(w, "relay_address", "Relay address", relay_address_, "relay.example.com:7879");
      text(w, "relay_key_note", "The key your driftwire-relay was started with. Your server keeps it; " + me + " doesn't.",
           "secondary");
      secure(w, sid("relay_key"), "Relay key");
      stack(w, "relay_buttons", 8, "horizontal");
      button(w, "relay_cancel", "Cancel");
      button(w, "relay_save", "Save relay", busy, "primary");
      end(w);
      end(w);
    }
  };

  const auto folder_rows = [&] {
    const bool can_back_up = s.has("backup");
    bool has_backup = false;
    for (std::size_t i = 0; i < s.folders.size(); ++i) {
      const folder_row& f = s.folders[i];
      has_backup = has_backup || f.backup;
      const std::string id = row_hash("fo", f.id);
      std::string detail = f.path;
      if (f.backup) {
        detail += " \xC2\xB7 " + gigabytes(f.used) +
                  (f.limit >= kNoLimit ? " GB used, no limit, keeps " : " of " + gigabytes(f.limit) + " GB used, keeps ") +
                  gigabytes(f.reserve) + " GB free. ";
        detail += f.indexed ? "Indexed by " + me + ": what phones send reaches search after the next scan."
                            : "Not in Local search on " + me + " yet: add this folder there so what phones send reaches search.";
      }
      row(w, id, f.backup ? f.label + " \xC2\xB7 phone backup" : f.label, detail);
      if (f.backup) button(w, id + "_limit", "Change limit", busy, "plain", "Change the storage limit of " + f.label);
      if (!f.catalogue()) button(w, id + "_stop", "Stop sharing", busy, "plain", "Stop sharing " + f.label);
      end_row(w);
      if (editing_ == f.id) {
        stack(w, id + "_edit", 8, "horizontal");
        toggle(w, "edit_no_limit", "No storage limit", edit_no_limit_);
        if (!edit_no_limit_) field(w, "edit_limit", "Storage limit in gigabytes", edit_limit_, "GB");
        field(w, "edit_reserve", "Free space to keep on the server, in gigabytes", edit_reserve_, "GB");
        button(w, "edit_save", "Save", busy, "primary");
        button(w, "edit_cancel", "Cancel");
        end(w);
      }
    }
    if (can_back_up && !has_backup) {
      row(w, "backup_none", "Phone backup",
          "Not set up. Add a backup folder, and phones that back up save their new photos and videos into it.");
      end_row(w);
    }
    if (!adding_folder_) {
      stack(w, "folder_add_row", 8, "horizontal");
      sym_button(w, "folder_add_open", "Add folder\xE2\x80\xA6", "plus", busy, "plain", "Share another folder with your phone");
      if (can_back_up) {
        sym_button(w, "backup_add_open", "Add backup folder\xE2\x80\xA6", "sync", busy, "plain", "Add a folder phones back up into");
      }
      end(w);
      return;
    }
    stack(w, "new_folder", 8, "vertical");
    text(w, "new_title", new_backup_ ? "Add a backup folder" : "Add a folder", "title");
    if (new_backup_) {
      text(w, "new_backup_note",
           new_no_limit_ ? "Phones that back up save their new photos and videos here until only the free space you set is left."
                         : "Phones that back up save their new photos and videos here, up to the limit, and leave the free space you set.",
           "secondary");
    }
    field(w, "new_label", "Name of the new shared folder", new_label_,
          new_path_.empty() ? "Name on your phone" : share_label(new_path_));
    if (server_here_) {
      // The server is this computer: its folders are chosen, not typed.
      pick_folder(w, "new_path", "Folder on " + me + " to share", new_path_, "Choose a folder or drive\xE2\x80\xA6", busy);
    } else {
      field(w, "new_path", "Path of the new shared folder on the server", new_path_,
            "Folder on the server, like /volume1/Video or /Volumes/Drive/Video");
    }
    toggle(w, "new_backup", "Phones back up to this folder", new_backup_, !can_back_up);
    if (new_backup_) {
      stack(w, "new_sizes", 8, "horizontal");
      toggle(w, "new_no_limit", "No storage limit", new_no_limit_);
      if (!new_no_limit_) field(w, "new_limit", "Storage limit in gigabytes", new_limit_, "GB");
      field(w, "new_reserve", "Free space to keep on the server, in gigabytes", new_reserve_, "GB");
      end(w);
    }
    stack(w, "new_buttons", 8, "horizontal");
    button(w, "new_cancel", "Cancel", false, "plain", "Don't add a folder");
    button(w, "new_add", new_backup_ ? "Add backup folder" : "Add folder", busy, "primary",
           new_backup_ ? "Add the backup folder" : "Add the shared folder");
    end(w);
    end(w);
  };

  const auto other_publisher_rows = [&] {
    row(w, "other", "Published from another computer",
        "Key " + s.other_fingerprint +
            ". Ask it to hand over, and phones follow by themselves. If it's gone, start over and scan each phone again.");
    button(w, "takeover_ask", "Ask to hand over", busy);
    if (!confirm_restart_) button(w, "restart_open", "Start over\xE2\x80\xA6", busy);
    end_row(w);
    if (confirm_restart_) {
      row(w, "restart", "Start over from " + me + "?", "Every phone will have to scan a new code.");
      button(w, "restart_cancel", "Cancel");
      button(w, "restart_go", "Start over", busy, "destructive");
      end_row(w);
    }
  };

  const auto asking_rows = [&] {
    row(w, "asking", s.asking_name + " wants to publish this library",
        "Its key is " + s.asking_fingerprint + ". Check it matches what that computer shows.");
    if (!confirm_hand_over_) button(w, "handover_open", "Hand over\xE2\x80\xA6", busy);
    end_row(w);
    if (confirm_hand_over_) {
      row(w, "handover", "Hand this library to " + s.asking_name + "?",
          Me + " will stop publishing it. Phones follow by themselves.");
      button(w, "handover_cancel", "Cancel");
      button(w, "handover_go", "Hand over", busy, "primary");
      end_row(w);
    }
  };

  const auto library_folder_row = [&] {
    row(w, "folder", "Folder on your server",
        s.folder.empty() ? "Where your phone reads your library. Nothing is written there until you choose it." : s.folder);
    pick_folder(w, "folder_pick", "Choose the folder on your server", "", s.folder.empty() ? "Choose\xE2\x80\xA6" : "Change\xE2\x80\xA6",
                busy || (s.catalogue && s.catalogue->running));
    end_row(w);
  };
  const auto mismatch_rows = [&] {
    if (s.mismatch) {
      row(w, "mismatch", "The share doesn't match " + me,
          "Its library.json names another library or an older epoch, perhaps after a restore. " + Me +
              " goes on publishing its own; phones will refuse what doesn't match until it is fixed.");
      end_row(w);
    }
    if (s.other_publisher) other_publisher_rows();
    if (!s.asking_name.empty()) asking_rows();
  };

  // The claimed library: Server, Phones, Folders, Away from home, then this
  // computer's Drives and Users.
  const auto claimed_sections = [&] {
    section(w, "sec_server", "computer", "Server");
    if (host_here) host_rows();
    mismatch_rows();
    passphrase_rows();
    end_section(w);

    section(w, "sec_phones", "phone", "Phones and computers");
    code_rows();
    phone_rows();
    phone_lock_rows();
    end_section(w);

    section(w, "sec_folders", "folder", "Folders and backup");
    library_folder_row();
    search_rows();
    folder_rows();
    end_section(w);

    section(w, "sec_away", "globe", "Away from home");
    if (host_here) duck_rows();
    row(w, "local_row", "Address on your network", "How phones and computers reach your server at home.");
    end_row(w);
    field(w, "local", "Address on your network", local_, "server.local:7878", busy);
    public_rows(true);
    relay_rows();
    // The VPN: this computer's own server, or a NAS that offers one.
    if (host_here || s.has("vpn")) vpn_rows();
    end_section(w);

    if (host_here) {
      section(w, "sec_drives", "drive", "Drives");
      drives_rows(w, s, drives_, busy, me);
      end_section(w);
      // People's own accounts (the CLI's `host users`): each computer is a user by itself now (§12),
      // so this shows only where someone made one.
      if (s.users && !s.users->empty()) {
        section(w, "sec_users", "person", "People");
        here_users_rows();
        end_section(w);
      } else if (!users_.refreshed) {
        users_.refreshed = true;
        queued_.push_back(R"({"do":"users_refresh"})");
      }
    }
  };

  const auto library_rows = [&] {
    if (sections) {
      claimed_sections();
      return;
    }
    library_folder_row();
    if (s.folder.empty()) return;
    search_rows();
    mismatch_rows();
    claim_rows();  // a folder, not claimed yet (claimed: the sections above)
  };

  const auto this_computer_rows = [&] {
    if (!(s.host && s.host->installed)) {
      std::string install;
      if (computer_ == computer::mac) {
        install = "This Mac needs the driftwire program to be the server. Install it once with brew install longtimeno-c/tap/driftwire (no administrator), then choose Check again.";
      } else if (computer_ == computer::pc) {
        install = "This PC needs the driftwire program to be the server. Install it once in PowerShell with irm https://longtimeno-c.github.io/mediaviewer/driftwire/install.ps1 | iex (no administrator), then choose Check again.";
      } else {
        install = "This computer needs the driftwire program to be the server. Install it from your package manager, then choose Check again.";
      }
      row(w, "program", "The driftwire program", install);
      button(w, "host_check", "Check again", busy);
      end_row(w);
      return;
    }
    for (std::size_t i = 0; i < host_folders_.size(); ++i) {
      const host_folder& f = host_folders_[i];
      const std::string label = f.backup ? std::string("Phone backup") : share_label(f.path);
      const std::string id = "hf" + std::to_string(i);
      row(w, id, f.backup ? label + " \xC2\xB7 phones back up here" : label, f.path);
      button(w, id + "_remove", "Remove", busy, "plain", "Don't share " + label);
      end_row(w);
    }
    row(w, "host_folders", "Folders to share",
        host_folders_.empty() ? "A folder or a whole drive your phone reads, and a folder phones back up into if you want one."
                              : "Your phone reads these. The first one holds the library.");
    pick_folder(w, "host_add", "Add a folder or drive to share", "", "Add folder\xE2\x80\xA6", busy);
    pick_folder(w, "host_add_backup", "Add a folder for phones to back up into", "", "Add backup folder\xE2\x80\xA6", busy);
    end_row(w);
    if (!(s.host && s.host->set_up)) drives_rows(w, s, drives_, busy, me);
    row(w, "duck", "DuckDNS name",
        "Optional, free at duckdns.org: how your phone finds " + me +
            " away from home. DuckDNS learns your home's address, nothing about your files.");
    end_row(w);
    field(w, "duck_name", "DuckDNS name", duck_name_, "home.duckdns.org", busy);
    if (!trim(duck_name_).empty()) {
      text(w, "duck_token_note", "DuckDNS token: from your duckdns.org page. Kept by the server on " + me + ", never shown again.",
           "secondary");
      secure(w, sid("duck_token"), "DuckDNS token");
    }
    row(w, "host_go_row", "Set up " + me,
        "It runs while you're logged in, starts by itself when you log in, and keeps " + me +
            " awake while it serves (the display may still sleep). No administrator.");
    button(w, "host_setup", "Set up", busy, "primary", "Set up " + me + " as your server");
    end_row(w);
  };

  // Until a service is claimed; and again after a setup on this computer that stopped part way.
  if (!s.claimed && (s.folder.empty() || (s.host && s.host->set_up))) {
    row(w, "server", "Your server",
        "Where your phone reads your library: " + me +
            ", a Synology, or another computer you run. Each works the same way.");
    if (!setup_open_) button(w, "setup_open", "Set up the service\xE2\x80\xA6", false, "primary");
    end_row(w);
    if (setup_open_) {
      choice(w, "setup_kind", "Where the service runs",
             {{"this", "This computer"}, {"synology", "A Synology"}, {"other", "Something else"}}, setup_kind_);
      if (setup_kind_ == "this") {
        this_computer_rows();
      } else if (setup_kind_ == "synology") {
        text(w, "synology_note",
             "Install the MediaViewer package on your Synology: Package Center \xE2\x86\x92 Manual Install, choose the file, accept the warning about a package not from Synology, and pick the shared folder. Then choose that folder below and claim it.",
             "secondary");
        library_rows();
      } else {
        text(w, "other_note",
             "Run driftwire serve on the computer that keeps your library (driftwire serve init, then driftwire serve). Then choose its folder below and claim it.",
             "secondary");
        library_rows();
      }
    }
  } else {
    library_rows();
  }

  // The link's last refusal, or this screen's own line.
  std::string e;
  const std::string& r = s.error;
  if (r.empty()) e = note_;
  else if (r == "refused") e = "The service said no. It takes a claim only from its own network, and only once.";
  else if (r == "unreachable") e = "Couldn't reach the service.";
  else if (r == "bad_address") e = "That isn't an address. Use name:port.";
  else if (r == "too_many") e = "Too many phones are paired. Remove one first.";
  else if (r == "no_folder" || r == "not_published") e = "Choose the folder on your server first.";
  else if (r == "other_library") e = "That folder holds another library's catalogue.";
  else if (r == "no_key_store") e = "This copy of MediaViewer can't keep a signing key.";
  else if (r == "revoke_waits") e = "Removed here. Your server will be told when it can be reached.";
  else if (r == "no_driftwire") e = "This copy of MediaViewer can't keep phone keys.";
  else if (r == "no_local_search") e = "Install Local search to publish a catalogue.";
  else if (r == "needs_unlock") e = "Enter the server passphrase to do that.";
  else if (r == "passphrase") e = "That is not the server passphrase.";
  else if (r == "passphrase_short") e = "A passphrase needs at least 10 characters.";
  else if (r == "no_passphrase") e = "This server has no passphrase yet. Enter a new one twice to choose it.";
  else if (r == "slow_down") e = "Try again in a moment.";
  else if (r == "wrong_service") e = "That is a different server from the one this computer claimed.";
  else if (r == "no_driftwire_program") e = "Install the driftwire program first, then choose Check again.";
  else if (r == "host_no_folders") e = "Choose a folder for your phone to read.";
  else if (r == "host_no_library") e = "Choose a folder for your phone to read, not only a backup folder.";
  else if (r == "host_twice") e = "That folder is in the list twice.";
  else if (r == "host_domain") e.clear();  // the VPN add-on's Host section says it (vpn_state)
  else if (r == "host_bad_name") e = "That isn't a DuckDNS name. Use the name you chose there, like home or home.duckdns.org.";
  else if (r == "host_bad_token") e = "That isn't a DuckDNS token. Copy it from duckdns.org; it looks like 1a2b3c4d-\xE2\x80\xA6";
  else if (r == "host_share") e = s.host_said.empty() ? "The folder couldn't be shared." : "Couldn't share it: " + s.host_said;
  else if (r == "host_name") e = s.host_said.empty() ? "DuckDNS didn't take the name." : "DuckDNS: " + s.host_said;
  else if (r == "host_start") e = s.host_said.empty() ? "The server didn't start." : "The server didn't start: " + s.host_said;
  else if (r == "host_convert") e = s.host_said.empty() ? "The server's setting wasn't changed." : "The server's setting wasn't changed: " + s.host_said;
  else if (r == "host_tidy_mac") e = s.host_said.empty() ? "The server's setting wasn't changed." : "The server's setting wasn't changed: " + s.host_said;
  else if (r == "host_stop") e = s.host_said.empty() ? "The server didn't stop." : "The server didn't stop: " + s.host_said;
  else if (r == "host_vpn") e = s.host_said.empty() ? "The VPN wasn't changed." : "The VPN wasn't changed: " + s.host_said;
  else if (r == "host_not_listening") e = "The server started but isn't answering yet. Another program may be using its port.";
  else if (r == "host_no_network") e = "Claimed, but " + me + " isn't on a network, so a phone can't reach it yet.";
  else if (r == "host_failed") e = "The driftwire program couldn't be run.";
  else if (r == "host_users")
    e = s.host_said.empty() ? Me + "'s file sharing wasn't changed." : "File sharing: " + s.host_said;
  else if (r == "host_drives") e = "The drives on " + me + " couldn't be read. Connect them and try again.";
  else if (r == "host_drives_failed")
    e = s.host_said.empty() ? "The drives weren't changed." : "The drives weren't changed: " + s.host_said;
  else if (r == "locked_out")
    e = "Too many tries. Try again at " + clock_text(s.locked_until) +
        ", or reset it on the server with driftwire serve passphrase reset.";
  else if (r == "nas_too_old")
    e = s.claimed && (s.nas_passphrase.empty() || s.nas_passphrase == "none")
            ? "Claimed. Update the service on your server to protect it with a passphrase."
            : "Update the service on your server to use this.";
  else e = "That didn't work.";
  if (!e.empty() && !(r == "host_name" && duck_error_drawn)) text(w, "error", e, "secondary");

  end(w);
  return w.take();
}

// ---- events ---------------------------------------------------------------------------------

namespace {

std::string value_string(std::string_view value_json) {
  const auto v = json::parse(value_json, 2);
  return v && v->k == json::kind::string ? v->s : std::string();
}
bool value_bool(std::string_view value_json) {
  const auto v = json::parse(value_json, 2);
  return v && v->k == json::kind::boolean && v->b;
}
// The index in "ph3_remove" after `prefix`, and the rest ("_remove").
bool split_row(std::string_view node, std::string_view prefix, std::size_t& index, std::string_view& rest) {
  if (node.substr(0, prefix.size()) != prefix) return false;
  std::size_t i = prefix.size(), n = 0;
  bool any = false;
  while (i < node.size() && node[i] >= '0' && node[i] <= '9') {
    n = n * 10 + static_cast<std::size_t>(node[i] - '0');
    ++i;
    any = true;
  }
  if (!any) return false;
  index = n;
  rest = node.substr(i);
  return true;
}

// "ph<hash>_remove": the row whose id hashes to <hash> in `of` (now), and "_remove".
bool find_row(std::string_view node, const char* prefix, const std::vector<std::string>& of, std::size_t& index,
              std::string_view& rest) {
  const std::size_t p = std::strlen(prefix), n = p + 16;
  if (node.size() < n || node.substr(0, p) != prefix) return false;
  const std::string id(node.substr(0, n));
  for (std::size_t i = 0; i < of.size(); ++i) {
    if (row_hash(prefix, of[i]) == id) {
      index = i;
      rest = node.substr(n);
      return true;
    }
  }
  return false;
}

struct req {
  writer w;
  req(const char* what) { w.begin_object().key("do").string(what); }
  req& s(const char* k, const std::string& v) {
    w.key(k).string(v);
    return *this;
  }
  req& i(const char* k, std::int64_t v) {
    w.key(k).integer(v);
    return *this;
  }
  req& b(const char* k, bool v) {
    w.key(k).boolean(v);
    return *this;
  }
  std::string done() { return w.end_object().take(); }
};

}  // namespace

bool screen::holds_secret() const noexcept {
  return !passphrase_.empty() || !passphrase_again_.empty() || !unlock_with_.empty() || !relay_key_.empty() ||
         !lock_pin_.empty() || !lock_pin_again_.empty() ||
         !duck_token_.empty() || !users_.password.empty() || !users_.password_again.empty() ||
         !users_.unlock_with.empty();
}

std::vector<std::string> screen::on_event(std::string_view node, std::uint32_t kind, std::string_view value_json,
                                          std::int64_t now) {
  // "pass.3" is the field "pass" (its generation, build()); an older one's typing is dropped.
  std::string_view base = node;
  if (const auto dot = node.find('.'); dot != std::string_view::npos) {
    if (node.substr(dot + 1) != std::to_string(secret_gen_)) return {};
    base = node.substr(0, dot);
  }
  const bool before = holds_secret();
  auto out = handle(base, kind, value_json, now);
  // Sent or dropped by a click or Return: the host draws empty secure fields.
  // Not on a change: that would empty a field still being typed in.
  if (before && !holds_secret() && kind != kChange) ++secret_gen_;
  return out;
}

std::vector<std::string> screen::handle(std::string_view node, std::uint32_t kind, std::string_view value_json,
                                        std::int64_t /*now*/) {
  std::vector<std::string> out;
  std::string_view rest_any;  // a row's control after its id (find_row)
  note_.clear();
  duck_note_.clear();
  const std::string v = kind == kChange || kind == kSubmit ? value_string(value_json) : std::string();

  // ---- typed (the tree keeps plain ones; secure ones stay here only) ----
  if (kind == kChange || kind == kSubmit) {
    if (node == "local") {
      local_ = v;
      if (claimed_) out.push_back(req("set_addresses").s("local", local_).s("public", public_).done());
    } else if (node == "public") {
      public_ = v;
      if (claimed_) out.push_back(req("set_addresses").s("local", local_).s("public", public_).done());
    } else if (node == "pass") {
      passphrase_ = v;
    } else if (node == "pass_again") {
      passphrase_again_ = v;
    } else if (node == "new_pass") {
      passphrase_ = v;
    } else if (node == "new_pass_again") {
      passphrase_again_ = v;
    } else if (node == "unlock_pass") {
      unlock_with_ = v;
      if (kind == kSubmit && !unlock_with_.empty()) {
        out.push_back(req("unlock").s("passphrase", unlock_with_).done());
        unlock_with_.clear();
      }
    } else if (node == "relay_address") {
      relay_address_ = v;
    } else if (node == "relay_key") {
      relay_key_ = v;
    } else if (node == "duck_name") {
      duck_name_ = v;
    } else if (node == "duck_token") {
      duck_token_ = v;
    } else if (node == "new_label") {
      new_label_ = v;
    } else if (node == "new_path") {
      new_path_ = v;
    } else if (node == "new_limit") {
      new_limit_ = v;
    } else if (node == "new_reserve") {
      new_reserve_ = v;
    } else if (node == "edit_limit") {
      edit_limit_ = v;
    } else if (node == "edit_reserve") {
      edit_reserve_ = v;
    } else if (node == "lock_pin") {
      lock_pin_ = v;
    } else if (node == "lock_pin_again") {
      lock_pin_again_ = v;
    } else if (node == "phone_lock") {
      // On asks for the PIN first (lock_pin_set sends both); off goes now (it needs the unlock).
      if (value_bool(value_json)) {
        choosing_pin_ = true;
      } else {
        choosing_pin_ = false;
        lock_pin_.clear();
        lock_pin_again_.clear();
        out.push_back(req("phone_lock").b("on", false).done());
      }
    } else if (node == "host_convert") {
      out.push_back(req("host_convert").b("on", value_bool(value_json)).done());
    } else if (node == "host_tidy_mac") {
      out.push_back(req("host_tidy_mac").b("on", value_bool(value_json)).done());
    } else if (node == "new_no_limit") {
      new_no_limit_ = value_bool(value_json);
    } else if (node == "edit_no_limit") {
      edit_no_limit_ = value_bool(value_json);
    } else if (node == "new_backup") {
      new_backup_ = value_bool(value_json);
      // A suggestion the owner changes; the service refuses past what is really free.
      if (new_backup_ && new_limit_.empty()) new_limit_ = "1000";
    } else if (node == "code_for") {
      code_for_ = std::strtoll(v.c_str(), nullptr, 10);
    } else if (node == "setup_kind") {
      if (v == "this" || v == "synology" || v == "other") setup_kind_ = v;
      if (setup_kind_ == "this") out.push_back(req("host_status").done());
    } else if (node == "folder_pick") {
      if (!v.empty()) out.push_back(req("folder").s("path", v).done());
    } else if (node == "dr_label") {
      drives_.label = v;
    } else if (node == "dr_keep_from") {
      drives_.copy_from = v;
      if (drives_.copy_to == v) drives_.copy_to.clear();  // the other one, as drawn next
    } else if (node == "dr_keep_to") {
      drives_.copy_to = v;
    } else if (node == "dr_rep_typed") {
      drives_.replace_typed = v;
    } else if (node == "dr_rep_pick") {
      drives_.replace_with = v;
      drives_.replace_typed.clear();
    } else if (node == "us_name") {
      users_.name = v;
    } else if (node == "us_role") {
      if (v == "view" || v == "change" || v == "admin") users_.role = v;
    } else if (node == "us_pass") {
      users_.password = v;
    } else if (node == "us_pass2") {
      users_.password_again = v;
    } else if (node == "us_unlock") {
      users_.unlock_with = v;
      if (kind == kSubmit && !v.empty()) {
        out.push_back(req("unlock").s("passphrase", v).done());
        users_.unlock_with.clear();
      }
    } else if (std::size_t di = 0; find_row(node, "dk", disk_ids_, di, rest_any)) {
      // A drive picked or let go: the choices for what is picked now, in the list's order.
      const std::string id = disk_ids_[di];
      std::erase(drives_.picked, id);
      if (value_bool(value_json)) drives_.picked.push_back(id);
      std::vector<std::string> ordered;
      for (const std::string& k : disk_ids_) {
        if (std::find(drives_.picked.begin(), drives_.picked.end(), k) != drives_.picked.end()) ordered.push_back(k);
      }
      drives_.picked = ordered;
      drives_.choice.clear();
      if (!ordered.empty()) {
        writer rw;
        rw.begin_object().key("do").string("host_drives_choices").key("ids").begin_array();
        for (const std::string& k : ordered) rw.string(k);
        out.push_back(rw.end_array().end_object().take());
      }
    } else if (std::size_t ti = 0; find_row(node, "dt", disk_ids_, ti, rest_any)) {
      const std::string id = disk_ids_[ti];
      bool set = false;
      for (auto& [k, t] : drives_.typed) {
        if (k == id) {
          t = v;
          set = true;
        }
      }
      if (!set) drives_.typed.emplace_back(id, v);
    } else if (std::size_t ui = 0; find_row(node, "us", user_names_, ui, rest_any)) {
      if (rest_any == "_role" && (v == "view" || v == "change" || v == "admin")) {
        writer rw;
        rw.begin_object().key("do").string("user_set").key("name").string(user_names_[ui]).key("role").string(v);
        if (!user_folders_[ui].empty()) {
          rw.key("folders").begin_array();
          for (const std::string& f : user_folders_[ui]) rw.string(f);
          rw.end_array();
        }
        out.push_back(rw.end_object().take());
      }
    } else if (node == "host_add" || node == "host_add_backup") {
      const bool backup = node == "host_add_backup";
      const bool there = std::any_of(host_folders_.begin(), host_folders_.end(),
                                     [&](const host_folder& f) { return f.path == v; });
      if (!v.empty() && !there) host_folders_.push_back({v, backup});
    } else {
      std::size_t i = 0;
      std::string_view rest;
      if (find_row(node, "ph", phone_keys_, i, rest)) {
        if (rest == "_access" && !v.empty()) {
          const std::int64_t secs = v == "unlimited" ? 0 : std::strtoll(v.c_str(), nullptr, 10);
          out.push_back(req("grant").s("key", phone_keys_[i]).i("for_s", secs).done());
        } else if (rest == "_backup") {
          out.push_back(req("phone_backup").s("key", phone_keys_[i]).b("on", value_bool(value_json)).done());
        } else if (rest == "_role" && (v == "view" || v == "change")) {
          // A computer's role is its backup switch on the service ("change" may write).
          out.push_back(req("phone_backup").s("key", phone_keys_[i]).b("on", v == "change").done());
        } else if (rest == "_name") {
          rename_text_ = v;
        } else if (rest == "_person") {
          out.push_back(req("device_person").s("key", phone_keys_[i]).s("person", v).done());
        }
      } else if (find_row(node, "pe", person_names_, i, rest)) {
        if (rest == "_role" && (v == "view" || v == "change")) {
          out.push_back(req("person_set").s("name", person_names_[i]).s("role", v).done());
        }
      } else if (node == "pe_new_name") {
        new_person_ = v;
      } else if (node == "pe_new_role" && (v == "view" || v == "change")) {
        new_person_role_ = v;
      }
    }
    return out;
  }
  if (kind != kClick) return out;

  // ---- clicks ----
  if (node == "setup_open") {
    setup_open_ = true;
    out.push_back(req("host_status").done());
  } else if (node == "host_check") {
    out.push_back(req("host_status").done());
  } else if (node == "host_start") {
    out.push_back(req("host_start").done());
  } else if (node == "host_stop") {
    out.push_back(req("host_stop").done());
  } else if (node == "duck_change") {
    duck_change_ = true;
    duck_name_.clear();
    duck_token_.clear();
  } else if (node == "duck_cancel") {
    duck_change_ = false;
    duck_token_.clear();
  } else if (node == "duck_save") {
    // Checked as the server checks them, so a bad paste keeps the form (and the token) open.
    const auto name = self_host::parse_subdomain(duck_name_);
    if (trim(duck_name_).empty()) {
      duck_note_ = "Type the DuckDNS name you chose at duckdns.org, like home.";
    } else if (!name) {
      duck_note_ = "That isn't a DuckDNS name. Use the name you chose there, like home or home.duckdns.org.";
    } else if (duck_token_.empty()) {
      duck_note_ = "Paste the DuckDNS token too.";
    } else if (!self_host::parse_token(duck_token_)) {
      duck_note_ = "That isn't a DuckDNS token. Copy it from duckdns.org; it looks like 1a2b3c4d-\xE2\x80\xA6";
    } else {
      out.push_back(req("host_name").s("duckdns", *name).s("duckdns_token", duck_token_).done());
      duck_token_.clear();  // handed on; the server keeps it, this computer doesn't
      duck_change_ = false;
    }
  } else if (node == "host_setup") {
    const bool any_library = std::any_of(host_folders_.begin(), host_folders_.end(),
                                         [](const host_folder& f) { return !f.backup; });
    const std::string name = trim(duck_name_);
    if (!any_library) {
      note_ = "Choose a folder for your phone to read.";
    } else if (!name.empty() && duck_token_.empty()) {
      note_ = "Paste the DuckDNS token too, or leave the name empty.";
    } else {
      // The folders phones read first: the first of them holds the library.
      writer w;
      w.begin_object().key("do").string("host_setup").key("folders").begin_array();
      for (int pass = 0; pass < 2; ++pass) {
        for (const host_folder& f : host_folders_) {
          if (f.backup != (pass == 1)) continue;
          w.begin_object().key("path").string(f.path).key("backup").boolean(f.backup);
          if (f.backup) w.key("label").string("Phone backup");
          w.end_object();
        }
      }
      w.end_array();
      if (!name.empty()) w.key("duckdns").string(name).key("duckdns_token").string(duck_token_);
      out.push_back(w.end_object().take());
      duck_token_.clear();  // handed on; the server keeps it, this computer doesn't
    }
  } else if (node == "publish") {
    out.push_back(req("publish").done());
  } else if (node == "publish_cancel") {
    out.push_back(req("cancel").done());
  } else if (node == "claim_go") {
    if (trim(local_).empty()) {
      note_ = "Type the server's address on your network first, like server.local:7878.";
    } else if (!passphrase_again_.empty() && passphrase_again_ != passphrase_) {
      note_ = "The two passphrases are not the same.";
    } else {
      req r("claim");
      r.s("local", local_).s("public", public_);
      if (!passphrase_.empty()) r.s("passphrase", passphrase_).b("new_passphrase", !passphrase_again_.empty());
      out.push_back(r.done());
    }
    passphrase_.clear();
    passphrase_again_.clear();
  } else if (node == "lock") {
    out.push_back(req("lock").done());
  } else if (node == "unlock_open") {
    unlock_wanted_ = true;
  } else if (node == "unlock_go") {
    if (!unlock_with_.empty()) out.push_back(req("unlock").s("passphrase", unlock_with_).done());
    unlock_with_.clear();
  } else if (node == "unlock_cancel") {
    unlock_wanted_ = false;
    unlock_with_.clear();
  } else if (node == "lock_pin_open") {
    choosing_pin_ = true;
    lock_pin_.clear();
    lock_pin_again_.clear();
  } else if (node == "lock_pin_cancel") {
    choosing_pin_ = false;
    lock_pin_.clear();
    lock_pin_again_.clear();
  } else if (node == "lock_pin_set") {
    const bool digits = lock_pin_.size() == 6 &&
                        std::all_of(lock_pin_.begin(), lock_pin_.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!digits) {
      note_ = "A PIN is 6 digits.";
    } else if (lock_pin_ != lock_pin_again_) {
      note_ = "The two PINs are not the same.";
    } else {
      out.push_back(req("phone_lock").b("on", true).s("pin", lock_pin_).done());
      choosing_pin_ = false;
    }
    lock_pin_.clear();
    lock_pin_again_.clear();
  } else if (node == "change_open") {
    changing_ = !changing_;
    passphrase_.clear();
    passphrase_again_.clear();
  } else if (node == "change_cancel") {
    changing_ = false;
    passphrase_.clear();
    passphrase_again_.clear();
  } else if (node == "change_set") {
    if (passphrase_.size() < 10) {
      note_ = "A passphrase needs at least 10 characters.";
    } else if (passphrase_ != passphrase_again_) {
      note_ = "The two passphrases are not the same.";
    } else {
      out.push_back(req("set_passphrase").s("passphrase", passphrase_).done());
      changing_ = false;
    }
    passphrase_.clear();
    passphrase_again_.clear();
  } else if (node == "pair") {
    // A server too old for guest codes gets a plain one, whatever was chosen before.
    out.push_back(req("pair").i("for_s", grants_ ? code_for_ : 0).done());
  } else if (node == "pair_stop") {
    out.push_back(req("pair_stop").done());
  } else if (node == "relay_remove") {
    out.push_back(req("set_relay").s("address", "").s("key", "").done());
  } else if (node == "relay_open") {
    relay_editing_ = !relay_editing_;
    relay_address_ = relay_now_;
    relay_key_.clear();
  } else if (node == "relay_cancel") {
    relay_editing_ = false;
    relay_key_.clear();
  } else if (node == "relay_save") {
    const std::string address = trim(relay_address_);
    if (address.empty()) {
      note_ = "Type the relay's address, like relay.example.com:7879.";
    } else if (relay_key_.size() < kRelayKeyMinimum) {
      note_ = "The relay key is at least 16 characters.";
    } else {
      out.push_back(req("set_relay").s("address", address).s("key", relay_key_).done());
      relay_editing_ = false;
    }
    relay_key_.clear();
  } else if (node == "new_add") {
    const std::string path = trim(new_path_);
    const std::string label = new_label_.empty() ? share_label(path) : new_label_;
    const std::int64_t limit = new_no_limit_ ? kNoLimit : bytes(new_limit_), reserve = bytes(new_reserve_);
    if (!server_path(path) || share_label(path).empty()) {
      note_ = server_here_ ? "Choose the folder to share." : "Type the folder's path on the server, starting with /.";
    } else if (new_backup_ && (limit <= 0 || reserve < 0)) {
      note_ = new_no_limit_ ? "Type the space to keep free, in GB."
                            : "Type the backup folder's limit and the space to keep free, in GB, or choose No storage limit.";
    } else {
      req r("add_folder");
      r.s("label", label).s("path", path);
      if (new_backup_) {
        r.s("backup", "1").s("limit", new_no_limit_ ? std::string("none") : std::to_string(limit));
        r.s("reserve", std::to_string(reserve));
      }
      out.push_back(r.done());
      new_label_.clear();
      new_path_.clear();
      new_backup_ = false;
      new_no_limit_ = false;
      adding_folder_ = false;
    }
  } else if (node == "folder_add_open" || node == "backup_add_open") {
    adding_folder_ = true;
    new_backup_ = node == "backup_add_open";
    // A suggestion the owner changes; the service refuses past what is really free.
    if (new_backup_ && new_limit_.empty()) new_limit_ = "1000";
  } else if (node == "new_cancel") {
    adding_folder_ = false;
    new_backup_ = false;
    new_no_limit_ = false;
  } else if (node == "edit_save") {
    const std::int64_t limit = edit_no_limit_ ? kNoLimit : bytes(edit_limit_), reserve = bytes(edit_reserve_);
    if (limit <= 0 || reserve < 0) {
      note_ = edit_no_limit_ ? "Type the space to keep free, in GB."
                             : "Type the limit and the space to keep free, in GB, or choose No storage limit.";
    } else {
      out.push_back(req("set_backup")
                        .s("id", editing_)
                        .s("limit", edit_no_limit_ ? std::string("none") : std::to_string(limit))
                        .s("reserve", std::to_string(reserve))
                        .done());
      editing_.clear();
    }
  } else if (node == "edit_cancel") {
    editing_.clear();
  } else if (node == "dr_open") {
    drives_.open = true;
    out.push_back(req("host_drives").done());
  } else if (node == "dr_check") {
    out.push_back(req("host_drives").done());
  } else if (node == "dr_close" || node == "dr_back" || node == "dr_for_copy" || node == "dr_for_share" ||
             node == "dr_for_combine") {
    if (node == "dr_close") drives_.open = false;
    drives_.purpose = node.substr(0, 7) == "dr_for_" ? std::string(node.substr(7)) : std::string();
    drives_.picked.clear();
    drives_.choice.clear();
    drives_.typed.clear();
    drives_.copy_from.clear();
    drives_.copy_to.clear();
  } else if (node.substr(0, 6) == "dropt_") {
    const std::string c(node.substr(6));
    if (std::find(offered_.begin(), offered_.end(), c) != offered_.end()) {
      drives_.choice = c;
      drives_.typed.clear();
      if (c != "separate" && drives_.label.empty()) drives_.label = "Photos";
    }
  } else if (node == "dr_share" || node == "dr_combine") {
    // Share drives as they are is the program's Separate, when it offers it for the drives picked.
    if (drives_.purpose == "share") {
      drives_.choice.clear();
      if (std::find(offered_.begin(), offered_.end(), "separate") != offered_.end()) drives_.choice = "separate";
    }
    const bool erases = drives_.choice != "separate";
    std::vector<std::string> typed, names;
    for (const std::string& id : drives_.picked) {
      typed.push_back(typed_for(drives_, id));
      for (std::size_t i = 0; i < disk_ids_.size(); ++i) {
        if (disk_ids_[i] == id) names.push_back(disk_names_[i]);
      }
    }
    if (drives_.picked.empty() || drives_.choice.empty() || (node == "dr_share") == erases) {
      // nothing chosen, or the other button
    } else if (erases && !good_drive_label(trim(drives_.label))) {
      note_ = "Name the combined drive: 1 to 27 letters, digits, spaces, - or _.";
    } else if (erases && !drive_names_match(typed, names)) {
      note_ = "Type each drive's name exactly as shown to erase it.";
    } else {
      writer rw;
      rw.begin_object().key("do").string("host_drives_combine").key("choice").string(drives_.choice).key("ids").begin_array();
      for (const std::string& id : drives_.picked) rw.string(id);
      rw.end_array();
      if (erases) {
        rw.key("label").string(trim(drives_.label)).key("names").begin_array();
        for (const std::string& t : typed) rw.string(trim(t));
        rw.end_array();
      }
      out.push_back(rw.end_object().take());
      drives_.asked = "combine";
      drives_.typed.clear();
      drives_.choice.clear();
      drives_.picked.clear();
    }
  } else if (node == "dr_keep_go") {
    // As drawn: the drives chosen, else the tree's defaults (most on it, onto most room).
    const std::string& from = drives_.copy_drawn;
    const std::string& to = drives_.copy_to_drawn;
    if (drives_.purpose == "copy" && !from.empty() && !to.empty() && from != to) {
      writer rw;
      rw.begin_object().key("do").string("host_drives_copy").key("ids").begin_array().string(from).string(to).end_array();
      out.push_back(rw.end_object().take());
      drives_.asked = "copy";
      drives_.purpose.clear();
      drives_.copy_from.clear();
      drives_.copy_to.clear();
    }
  } else if (node.substr(0, 2) == "cp" && node.size() > 5 && node.substr(node.size() - 5) == "_stop") {
    for (const std::string& label : copy_labels_) {
      if (row_hash("cp", label) + "_stop" == node) {
        writer rw;
        rw.begin_object().key("do").string("host_drives_copy_stop").key("label").string(label);
        out.push_back(rw.end_object().take());
      }
    }
  } else if (node == "dr_rep_cancel") {
    drives_.replacing.clear();
  } else if (node == "dr_rep_go") {
    std::string set_name, name;
    for (std::size_t i = 0; i < set_ids_.size(); ++i) {
      if (set_ids_[i] == drives_.replacing) set_name = set_names_[i];
    }
    for (std::size_t i = 0; i < disk_ids_.size(); ++i) {
      if (disk_ids_[i] == drives_.replace_with) name = disk_names_[i];
    }
    if (set_name.empty() || name.empty() || !drive_names_match({drives_.replace_typed}, {name})) {
      note_ = "Choose the new drive and type its name exactly as shown to erase it.";
    } else {
      writer rw;
      rw.begin_object().key("do").string("host_drives_replace").key("set").string(set_name).key("ids").begin_array();
      rw.string(drives_.replace_with).end_array().key("name").string(trim(drives_.replace_typed));
      out.push_back(rw.end_object().take());
      drives_.asked = "replace";
      drives_.replacing.clear();
      drives_.replace_with.clear();
      drives_.replace_typed.clear();
    }
  } else if (node == "us_add_open") {
    users_.adding = true;
  } else if (node == "us_add_cancel") {
    users_.adding = false;
    users_.name.clear();
    users_.role = "view";
    users_.password.clear();
    users_.password_again.clear();
  } else if (node == "us_add_go") {
    if (!valid_user_name(users_.name)) {
      note_ = "A user's name is lowercase letters and digits, starting with a letter, at most 20.";
    } else if (users_.password.size() < 8) {
      note_ = "A password needs at least 8 characters.";
    } else if (users_.password != users_.password_again) {
      note_ = "The two passwords are not the same.";
    } else {
      out.push_back(req("user_set").s("name", users_.name).s("role", users_.role).s("password", users_.password).done());
      users_.adding = false;
      users_.name.clear();
      users_.role = "view";
    }
    users_.password.clear();
    users_.password_again.clear();
  } else if (node == "us_unlock_go") {
    if (!users_.unlock_with.empty()) out.push_back(req("unlock").s("passphrase", users_.unlock_with).done());
    users_.unlock_with.clear();
  } else if (node == "us_apply" || node == "ph_share_apply") {
    out.push_back(req("users_apply").done());
  } else if (node == "takeover_ask") {
    out.push_back(req("takeover_ask").done());
  } else if (node == "restart_open") {
    confirm_restart_ = true;
  } else if (node == "restart_cancel") {
    confirm_restart_ = false;
  } else if (node == "restart_go") {
    confirm_restart_ = false;
    out.push_back(req("takeover_restart").done());
  } else if (node == "handover_open") {
    confirm_hand_over_ = true;
  } else if (node == "handover_cancel") {
    confirm_hand_over_ = false;
  } else if (node == "handover_go") {
    confirm_hand_over_ = false;
    if (!asking_key_.empty()) out.push_back(req("takeover_allow").s("key", asking_key_).done());
  } else {
    std::size_t i = 0;
    std::string_view rest;
    if (find_row(node, "ds", set_ids_, i, rest)) {
      if (rest == "_replace") {
        drives_.replacing = set_ids_[i];
        drives_.replace_with.clear();
        drives_.replace_typed.clear();
      }
    } else if (find_row(node, "us", user_names_, i, rest)) {
      if (rest == "_remove") out.push_back(req("user_remove").s("name", user_names_[i]).done());
    } else if (find_row(node, "ph", phone_keys_, i, rest)) {
      if (rest == "_remove") {
        out.push_back(req("revoke").s("key", phone_keys_[i]).done());
      } else if (rest == "_computer") {
        out.push_back(req("set_computer").s("key", phone_keys_[i]).done());
      } else if (rest == "_rename") {
        renaming_ = renaming_ == phone_keys_[i] ? std::string() : phone_keys_[i];
        rename_text_.clear();
      } else if (rest == "_name_cancel") {
        renaming_.clear();
      } else if (rest == "_name_save" && !trim(rename_text_).empty()) {
        out.push_back(req("rename").s("key", phone_keys_[i]).s("name", trim(rename_text_)).done());
        renaming_.clear();
      }
    } else if (find_row(node, "pe", person_names_, i, rest)) {
      if (rest == "_remove") out.push_back(req("person_remove").s("name", person_names_[i]).done());
    } else if (node == "people_add_open") {
      adding_person_ = true;
      new_person_.clear();
      new_person_role_ = "change";
    } else if (node == "pe_new_cancel") {
      adding_person_ = false;
    } else if (node == "pe_new_go" && !trim(new_person_).empty()) {
      out.push_back(req("person_set").s("name", trim(new_person_)).s("role", new_person_role_).done());
      adding_person_ = false;
    } else if (find_row(node, "fo", folder_ids_, i, rest)) {
      if (rest == "_stop") {
        out.push_back(req("remove_folder").s("id", folder_ids_[i]).done());
      } else if (rest == "_limit") {
        editing_ = folder_ids_[i];
        edit_no_limit_ = folder_limit_[i] >= kNoLimit;
        // Turning No storage limit off starts from a suggestion, as Add backup folder... does.
        edit_limit_ = edit_no_limit_ ? std::string("1000") : gigabytes(folder_limit_[i]);
        edit_reserve_ = gigabytes(folder_reserve_[i]);
      }
    } else if (split_row(node, "hf", i, rest) && i < host_folders_.size()) {
      if (rest == "_remove") host_folders_.erase(host_folders_.begin() + static_cast<std::ptrdiff_t>(i));
    }
  }
  return out;
}

void screen::forget_secrets() {
  if (holds_secret()) ++secret_gen_;
  users_.password.clear();
  users_.password_again.clear();
  users_.unlock_with.clear();
  users_.adding = false;
  users_.refreshed = false;  // asked again when the card opens again
  duck_token_.clear();
  relay_key_.clear();
  relay_editing_ = false;
  passphrase_.clear();
  passphrase_again_.clear();
  unlock_with_.clear();
  changing_ = false;
  unlock_wanted_ = false;
  lock_pin_.clear();
  lock_pin_again_.clear();
  choosing_pin_ = false;
  note_.clear();
  duck_note_.clear();
}

// ---- the VPN add-on's Host section (docs/plans/vpn-addon.md) -------------------------------

std::string screen::vpn_state(std::string_view state_json) const {
  const view s = parse(state_json);
  const bool here_host = s.host && s.host->set_up;
  const bool server = !here_host && s.claimed && s.has("vpn");
  writer w;
  w.begin_object();
  if (here_host) {
    const host_row& h = *s.host;
    w.key("where").string("here").key("title").string(std::string("VPN through ") + here());
    w.key("line").string(host_vpn_line(h, here())).key("on").boolean(h.vpn);
    // Its own domain (docs/plans/vpn-stealth.md §3): what it is, and what to add at its DNS.
    w.key("domain").string(h.domain);
    w.key("domain_line")
        .string(h.domain.empty()
                    ? "Optional: the code then carries your domain instead of the DuckDNS name, which some networks block."
                    : h.duckdns.empty() ? h.domain + ": point it at your home yourself."
                                        : h.domain + ": a CNAME to " + h.duckdns + ".duckdns.org, and _acme-challenge." +
                                              h.domain + " to _acme-challenge." + h.duckdns + ".duckdns.org.");
  } else if (server) {
    w.key("where").string("server").key("title").string("VPN through your server");
    w.key("line").string(nas_vpn_line(s)).key("on").boolean(s.nas_vpn_port != 0);
  } else {
    w.key("where").string("none");
  }
  const bool vpn_busy = s.busy == "host_vpn" || s.busy == "host_vpn_line" || s.busy == "nas_vpn" || s.busy == "host_domain";
  w.key("busy").boolean(vpn_busy);
  if ((here_host || server) && !s.relay_code.empty()) w.key("code").string(s.relay_code);
  if (s.error == "host_vpn") {
    w.key("error").string(s.host_said.empty() ? "The VPN wasn't changed." : "The VPN wasn't changed: " + s.host_said);
  } else if (s.error == "host_domain") {
    w.key("error").string(s.host_said.empty() ? "That isn't a domain, like vpn.example.com." : s.host_said);
  }
  w.end_object();
  return w.take();
}

std::string screen::vpn_request(std::string_view state_json, std::string_view method, bool on,
                                std::string_view domain) const {
  const view s = parse(state_json);
  const bool here_host = s.host && s.host->set_up;
  const bool server = !here_host && s.claimed && s.has("vpn");
  if (method == "vpn_code_hide") return req("host_vpn_hide").done();
  if (!here_host && !server) return {};
  if (method == "vpn_set") return req(here_host ? "host_vpn" : "nas_vpn").b("on", on).done();
  if (method == "vpn_domain") {
    // This computer's own: `host name domain` (a NAS keeps its name in DSM).
    if (!here_host || domain.empty()) return {};
    return req("host_domain").s("domain", std::string(domain)).done();
  }
  if (method == "vpn_code") {
    // On again: the same port, the key once more (the NAS); `host vpn on` again prints its line.
    return here_host ? req("host_vpn_line").done() : req("nas_vpn").b("on", true).done();
  }
  return {};
}

}  // namespace mv::phone::card
