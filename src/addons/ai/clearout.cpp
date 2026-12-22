// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/ai/clearout.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mv::ai::clearout {
namespace {

constexpr std::array<std::string_view, kPiles> kPileIds = {
    "likely_junk", "old_screenshots", "recent_screenshots", "screen_recordings", "downloaded_clips", "short_clips",
    "black_shots", "saved_from_apps", "memes_and_apps",     "rejected",          "old_documents",
    "still_silent_clips",
};

std::string lower_ascii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool starts(std::string_view s, std::string_view prefix) noexcept {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}
bool has(std::string_view s, std::string_view part) noexcept { return s.find(part) != std::string_view::npos; }
bool digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool hex(char c) noexcept { return digit(c) || (c >= 'a' && c <= 'f'); }
bool alnum(char c) noexcept {
  return digit(c) || (c >= 'a' && c <= 'z') || static_cast<unsigned char>(c) >= 0x80;
}
bool digits(std::string_view s, std::size_t at, std::size_t n) noexcept {
  if (s.size() < at + n) return false;
  for (std::size_t i = 0; i < n; ++i) {
    if (!digit(s[at + i])) return false;
  }
  return true;
}
// The name without its extension.
std::string_view stem(std::string_view name) noexcept {
  const std::size_t dot = name.rfind('.');
  return dot == std::string_view::npos || dot == 0 ? name : name.substr(0, dot);
}
std::string ext_of(std::string_view name) {
  const std::size_t dot = name.rfind('.');
  return dot == std::string_view::npos ? std::string() : lower_ascii(name.substr(dot + 1));
}
// `word` in `text` (both lower-case) with no letter or digit either side.
bool word_in(std::string_view text, std::string_view word) noexcept {
  for (std::size_t at = text.find(word); at != std::string_view::npos; at = text.find(word, at + 1)) {
    const bool before = at == 0 || !alnum(text[at - 1]);
    const std::size_t end = at + word.size();
    const bool after = end >= text.size() || !alnum(text[end]);
    if (before && after) return true;
  }
  return false;
}

// Screen sizes in pixels, short side first. `weak`: also a common video or
// export size (1080 x 1920), so it counts only with other signs.
struct screen_entry {
  std::uint32_t a, b;
  std::string_view name;
  bool weak;
};
constexpr screen_entry kScreens[] = {
    // iPhone
    {320, 480, "iPhone", false},
    {640, 960, "iPhone 4", false},
    {640, 1136, "iPhone SE", false},
    {750, 1334, "iPhone 8", false},
    {1242, 2208, "iPhone 8 Plus", false},
    {1125, 2436, "iPhone X", false},
    {828, 1792, "iPhone 11", false},
    {1242, 2688, "iPhone 11 Pro Max", false},
    {1080, 2340, "iPhone 13 mini", false},
    {1170, 2532, "iPhone 14", false},
    {1284, 2778, "iPhone 14 Plus", false},
    {1179, 2556, "iPhone 15", false},
    {1290, 2796, "iPhone 15 Pro Max", false},
    {1206, 2622, "iPhone 16 Pro", false},
    {1320, 2868, "iPhone 16 Pro Max", false},
    {1260, 2736, "iPhone Air", false},
    // iPhone screen recordings (ReplayKit scales to 1920 on the long side)
    {886, 1920, "iPhone screen recording", false},
    {888, 1920, "iPhone screen recording", false},
    {884, 1920, "iPhone screen recording", false},
    // iPad
    {768, 1024, "iPad", false},
    {1536, 2048, "iPad", false},
    {1620, 2160, "iPad", false},
    {1668, 2224, "iPad Air", false},
    {1640, 2360, "iPad Air", false},
    {1668, 2388, "iPad Pro 11-inch", false},
    {1668, 2420, "iPad Pro 11-inch", false},
    {2048, 2732, "iPad Pro 12.9-inch", false},
    {2064, 2752, "iPad Pro 13-inch", false},
    {1488, 2266, "iPad mini", false},
    // Mac (native and the default scaled modes)
    {800, 1280, "Mac", false},
    {900, 1440, "Mac", false},
    {1050, 1680, "Mac", false},
    {1600, 2560, "Mac", false},
    {1800, 2880, "Mac", false},
    {956, 1470, "MacBook Air", false},
    {1912, 2940, "MacBook Air", false},
    {1664, 2560, "MacBook Air", false},
    {1112, 1710, "MacBook Air", false},
    {2224, 3420, "MacBook Air", false},
    {982, 1512, "MacBook Pro 14-inch", false},
    {1964, 3024, "MacBook Pro 14-inch", false},
    {1117, 1728, "MacBook Pro 16-inch", false},
    {2234, 3456, "MacBook Pro 16-inch", false},
    {2520, 4480, "iMac", false},
    {2880, 5120, "Studio Display", false},
    {3384, 6016, "Pro Display XDR", false},
    // Android phones
    {1080, 2400, "Android phone", false},
    {1080, 2280, "Android phone", false},
    {1080, 2160, "Android phone", false},
    {1080, 2408, "Android phone", false},
    {1080, 2412, "Android phone", false},
    {1080, 2424, "Pixel", false},
    {1440, 3200, "Android phone", false},
    {1440, 3120, "Android phone", false},
    {1440, 3088, "Galaxy", false},
    {1440, 3040, "Galaxy", false},
    {1440, 2960, "Galaxy", false},
    {1344, 2992, "Pixel Pro", false},
    {1280, 2856, "Pixel Pro", false},
    {720, 1600, "Android phone", false},
    {720, 1520, "Android phone", false},
    // Also cameras' and video's sizes: only with other signs
    {1080, 1920, "a 1080p screen", true},
    {720, 1280, "a 720p screen", true},
    {1440, 2560, "a 1440p screen", true},
    {2160, 3840, "a 4K screen", true},
    {768, 1366, "a laptop screen", true},
    {1200, 1920, "a 1920 x 1200 screen", true},
    {900, 1600, "a 1600 x 900 screen", true},
    {864, 1536, "a laptop screen", true},
};

const screen_entry* find_screen(std::uint32_t w, std::uint32_t h) noexcept {
  const std::uint32_t a = std::min(w, h), b = std::max(w, h);
  if (a == 0) return nullptr;
  for (const screen_entry& s : kScreens) {
    if (s.a == a && s.b == b) return &s;
  }
  return nullptr;
}

constexpr looks_prompt kPrompts[] = {
    {look::photo, "a photo of people"},
    {look::photo, "a photo of a landscape"},
    {look::photo, "a photo of food"},
    {look::photo, "a photo of a pet"},
    {look::photo, "a photo of a building"},
    {look::photo, "a selfie"},
    {look::photo, "a photo of a child"},
    {look::photo, "a photo of a car"},
    {look::photo, "a photo of flowers"},
    {look::photo, "a photo of a beach"},
    {look::photo, "a photo of a city street"},
    {look::photo, "a photo of a room"},
    {look::app, "a screenshot of a phone app"},
    {look::app, "a screenshot of a web page"},
    {look::app, "a screenshot of a computer screen"},
    {look::app, "a screenshot of a map app"},
    {look::app, "a screenshot of a settings screen"},
    {look::chat, "a screenshot of a chat conversation"},
    {look::chat, "a screenshot of text messages"},
    {look::meme, "a meme with caption text"},
    {look::meme, "an internet meme"},
    {look::meme, "a funny picture with text on it"},
    {look::receipt, "a photo of a receipt"},
    {look::receipt, "an invoice"},
    {look::identity, "a photo of a passport"},
    {look::identity, "a photo of an identity card"},
    {look::identity, "a photo of a driving licence"},
    {look::ticket, "a boarding pass"},
    {look::ticket, "a ticket"},
    {look::ticket, "a QR code"},
    {look::document, "a photo of a document"},
    {look::document, "a scanned page of text"},
    {look::document, "a letter"},
    {look::document, "a form to fill in"},
    {look::pocket, "the inside of a pocket"},
    {look::pocket, "an accidental photo of the floor"},
    {look::pocket, "a dark blurry photo taken by accident"},
    {look::pocket, "a finger over the camera lens"},
};

float look_at(const facts& f, look k) noexcept { return f.look ? (*f.look)[static_cast<std::size_t>(k)] : 0.0f; }

}  // namespace

std::string_view pile_id(pile p) noexcept {
  const auto i = static_cast<std::size_t>(p);
  return i < kPiles ? kPileIds[i] : std::string_view();
}

std::optional<pile> pile_from_id(std::string_view id) noexcept {
  for (std::size_t i = 0; i < kPiles; ++i) {
    if (kPileIds[i] == id) return static_cast<pile>(i);
  }
  return std::nullopt;
}

std::string_view protect_id(std::uint32_t b) noexcept {
  switch (b) {
    case kFavourite: return "favourite";
    case kRated: return "rated";
    case kLabelled: return "labelled";
    case kInAlbum: return "in_album";
    case kNamedPerson: return "named_person";
    case kIdentity: return "identity";
    case kRecentDocument: return "document";
    case kEdited: return "edited";
    case kTooYoung: return "too_young";
    case kKept: return "kept";
    case kPileKept: return "pile_kept";
    case kLikeKept: return "like_kept";
    case kNotRead: return "not_read";
    default: return {};
  }
}

std::string_view reason_id(std::uint64_t b) noexcept {
  switch (b) {
    case kScreenshotFlag: return "screenshot";
    case kScreenshotName: return "screenshot_name";
    case kScreenSize: return "screen_size";
    case kPng: return "png";
    case kNoCamera: return "no_camera";
    case kRecordingFlag: return "screen_recording";
    case kRecordingName: return "screen_recording_name";
    case kShortClip: return "short";
    case kVertical: return "vertical";
    case kReencoded: return "reencoded";
    case kDownloadedName: return "downloaded_name";
    case kAppHandle: return "app_handle";
    case kBlack: return "black";
    case kBlank: return "blank";
    case kPocket: return "pocket";
    case kBlurry: return "blurry";
    case kMessagingName: return "messaging_name";
    case kMessagingSize: return "messaging_size";
    case kNoDate: return "no_date";
    case kLooksLikeApp: return "looks_app";
    case kLooksLikeChat: return "looks_chat";
    case kLooksLikeMeme: return "looks_meme";
    case kHasText: return "text";
    case kOverAYear: return "over_a_year";
    case kRejected: return "rejected";
    case kDocument: return "document";
    case kUuidName: return "app_name";
    case kStill: return "still";
    case kSilent: return "silent";
    case kAccidental: return "accidental";
    case kLooksLikeScreen: return "looks_screen";
    default: return {};
  }
}

std::span<const looks_prompt> looks_prompts() noexcept { return kPrompts; }

looks looks_of(std::span<const float> scores) noexcept {
  looks out{};
  if (scores.size() != std::size(kPrompts)) return out;
  float top = scores[0];
  for (float s : scores) top = std::max(top, s);
  float sum = 0;
  std::array<float, std::size(kPrompts)> e{};
  for (std::size_t i = 0; i < e.size(); ++i) {
    e[i] = std::exp((scores[i] - top) * kLooksScale);
    sum += e[i];
  }
  if (!(sum > 0)) return out;
  for (std::size_t i = 0; i < e.size(); ++i) out[static_cast<std::size_t>(kPrompts[i].kind)] += e[i] / sum;
  return out;
}

std::string_view screen_of(std::uint32_t width, std::uint32_t height) noexcept {
  const screen_entry* s = find_screen(width, height);
  return s ? s->name : std::string_view();
}

bool screenshot_name(std::string_view name) noexcept {
  static constexpr std::string_view kPrefixes[] = {
      "screenshot", "screen shot", "screen_shot", "bildschirmfoto", "capture d\xe2\x80\x99\xc3\xa9" "cran",
      "capture d'\xc3\xa9" "cran", "capture d'ecran", "capture d\xe2\x80\x99" "ecran", "schermata", "captura de pantalla",
      "captura de tela", "captura de ecr\xc3\xa3", "schermafbeelding", "sk\xc3\xa4rmavbild", "sk\xc3\xa4rmbild",
      "skjermbilde", "sk\xc3\xa6rmbillede", "n\xc3\xa4ytt\xc3\xb6kuva", "zrzut ekranu", "sn\xc3\xadmek obrazovky",
      "k\xc3\xa9perny\xc5\x91k\xc3\xa9p", "ekran resmi", "ekran g\xc3\xb6r\xc3\xbcnt\xc3\xbcs\xc3\xbc",
      // Russian, Japanese, Chinese, Korean: their own letters, not lower-cased
      "\xd1\x81\xd0\xbd\xd0\xb8\xd0\xbc\xd0\xbe\xd0\xba \xd1\x8d\xd0\xba\xd1\x80\xd0\xb0\xd0\xbd\xd0\xb0",
      "\xd0\xa1\xd0\xbd\xd0\xb8\xd0\xbc\xd0\xbe\xd0\xba \xd1\x8d\xd0\xba\xd1\x80\xd0\xb0\xd0\xbd\xd0\xb0",
      "\xe3\x82\xb9\xe3\x82\xaf\xe3\x83\xaa\xe3\x83\xbc\xe3\x83\xb3\xe3\x82\xb7\xe3\x83\xa7\xe3\x83\x83\xe3\x83\x88",
      "\xe5\xb1\x8f\xe5\xb9\x95\xe6\x88\xaa\xe5\x9b\xbe", "\xe6\x88\xaa\xe5\xb1\x8f",
      "\xe8\x9e\xa2\xe5\xb9\x95\xe6\x88\xaa\xe5\x9c\x96", "\xec\x8a\xa4\xed\x81\xac\xeb\xa6\xb0\xec\x83\xb7",
  };
  const std::string n = lower_ascii(name);
  for (std::string_view p : kPrefixes) {
    if (starts(n, p)) return true;
  }
  return false;
}

bool recording_name(std::string_view name) noexcept {
  static constexpr std::string_view kPrefixes[] = {
      "screen recording", "screenrecording", "screen_recording", "screen-recording", "rpreplay", "screenrecorder",
      "screen_record", "bildschirmaufnahme", "enregistrement de l\xe2\x80\x99\xc3\xa9" "cran",
      "enregistrement de l'\xc3\xa9" "cran", "grabaci\xc3\xb3n de pantalla", "registrazione schermo", "schermopname",
      "sk\xc3\xa4rminspelning", "xrecorder", "az_recorder",
  };
  const std::string n = lower_ascii(name);
  for (std::string_view p : kPrefixes) {
    if (starts(n, p)) return true;
  }
  return false;
}

bool messaging_name(std::string_view name) noexcept {
  const std::string n = lower_ascii(name);
  const std::string_view s = stem(n);
  // WhatsApp: IMG-20230101-WA0001, VID-…-WA…, and the desktop app's names.
  if ((starts(s, "img-") || starts(s, "vid-")) && digits(s, 4, 8) && s.compare(12, 3, "-wa") == 0) return true;
  if (starts(n, "whatsapp image") || starts(n, "whatsapp video") || starts(n, "whatsapp-image") ||
      starts(n, "whatsapp-video")) {
    return true;
  }
  // Telegram desktop: photo_2023-01-01_12-00-00; Signal: signal-2023-01-01-…
  if (starts(s, "photo_") && digits(s, 6, 4) && s.size() > 10 && s[10] == '-') return true;
  if (starts(s, "video_") && digits(s, 6, 4) && s.size() > 10 && s[10] == '-') return true;
  if (starts(s, "signal-") && digits(s, 7, 4)) return true;
  // Messenger, Snapchat, Telegram, Viber, LINE, KakaoTalk, WeChat
  if (starts(s, "received_") && digits(s, 9, 6)) return true;
  if (starts(s, "fb_img_") || starts(s, "snapchat-") || starts(s, "telegram") || starts(s, "viber_") ||
      starts(s, "line_") || starts(s, "kakaotalk_") || starts(s, "mmexport") || starts(s, "wechat")) {
    return true;
  }
  // Messages saves an attachment as image0.jpeg, image1.png, …
  if (starts(s, "image") && s.size() > 5 && s.size() <= 7 && digits(s, 5, s.size() - 5)) return true;
  return false;
}

bool downloaded_name(std::string_view name) noexcept {
  const std::string n = lower_ascii(name);
  static constexpr std::string_view kParts[] = {
      "tiktok", "snaptik", "ssstik", "musicallydown", "savefrom", "y2mate", "yt5s", "snapinsta",
      "instasave", "igram", "ytshorts", "reels_", "_reels", "shorts_", "tikmate", "savetik",
  };
  for (std::string_view p : kParts) {
    if (has(n, p)) return true;
  }
  // A TikTok video's id as its name: 19 digits.
  const std::string_view s = stem(n);
  if (s.size() == 19 && digits(s, 0, 19)) return true;
  // A browser's "download.mp4", "download (3).mp4"
  if (s == "download" || (starts(s, "download (") && s.back() == ')')) return true;
  return false;
}

bool uuid_name(std::string_view name) noexcept {
  const std::string n = lower_ascii(stem(name));
  if (n.size() < 36) return false;
  for (std::size_t i = 0; i < 36; ++i) {
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? n[i] != '-' : !hex(n[i])) return false;
  }
  return n.size() == 36 || !alnum(n[36]);
}

std::uint32_t document_words(std::string_view text) noexcept {
  if (text.empty()) return 0;
  const std::string t = lower_ascii(text);
  static constexpr std::string_view kIdWords[] = {
      "passport", "passeport", "reisepass", "pasaporte", "passaporto", "identity card", "id card",
      "identity document", "personalausweis", "carte d'identit\xc3\xa9", "carte d'identite", "carta d'identit\xc3\xa0",
      "documento nacional de identidad", "driving licence", "driving license", "driver license",
      "driver's license", "drivers license", "permis de conduire", "f\xc3\xbchrerschein", "fuhrerschein",
      "national insurance", "social security", "residence permit", "aufenthaltstitel",
  };
  for (std::string_view w : kIdWords) {
    if (word_in(t, w)) return kIdentity;
  }
  // A passport's machine-readable zone: "P<GBR…<<…"
  if (const std::size_t p = t.find("p<"); p != std::string::npos && (p == 0 || !alnum(t[p - 1])) &&
                                          t.find("<<", p) != std::string::npos) {
    return kIdentity;
  }
  static constexpr std::string_view kDocWords[] = {
      "receipt", "invoice", "vat", "subtotal", "sub-total", "total due", "amount due", "amount paid",
      "tax invoice", "order number", "rechnung", "quittung", "mwst", "facture", "re\xc3\xa7u",
      "ticket de caisse", "factura", "recibo", "ricevuta", "scontrino", "fattura", "boarding pass",
      "bordkarte", "carte d'embarquement", "e-ticket", "ticket", "booking reference", "confirmation number",
      "reservation", "itinerary", "warranty", "guarantee", "contract", "payslip", "pay slip", "bank statement",
      "statement of account", "tax return", "prescription",
  };
  for (std::string_view w : kDocWords) {
    if (word_in(t, w)) return kRecentDocument;
  }
  // "Total" or "Tax" with money on it.
  bool money = has(t, "\xc2\xa3") || has(t, "$") || has(t, "\xe2\x82\xac") || has(t, "\xc2\xa5");
  for (std::size_t i = 0; !money && i + 3 < t.size(); ++i) {
    money = digit(t[i]) && (t[i + 1] == '.' || t[i + 1] == ',') && digit(t[i + 2]) && digit(t[i + 3]) &&
            (i + 4 >= t.size() || !digit(t[i + 4]));
  }
  if (money && (word_in(t, "total") || word_in(t, "tax"))) return kRecentDocument;
  return 0;
}

verdict judge(const facts& f, const policy& p) {
  verdict v;
  const std::int64_t when = f.taken_at ? *f.taken_at : f.mtime;
  const std::int64_t age_days = p.now > when ? (p.now - when) / 86400 : 0;
  const std::uint32_t pf = f.photos_flags.value_or(0);
  const std::string ext = ext_of(f.name);
  const bool clip = f.kind == asset_kind::video;
  const bool still = f.kind == asset_kind::photo;
  const bool no_camera = f.camera && !*f.camera;
  const bool camera = f.camera && *f.camera;
  const screen_entry* screen = find_screen(f.width, f.height);
  const std::string text = lower_ascii(f.text);
  std::uint64_t r = 0;
  float s = 0;

  // ---- what it is ------------------------------------------------------------
  const float ui = look_at(f, look::app) + look_at(f, look::chat);
  const float doc_look = look_at(f, look::receipt) + look_at(f, look::ticket) + look_at(f, look::document);
  const std::uint32_t words = document_words(f.text);
  const bool identity = look_at(f, look::identity) >= 0.5f || (words & kIdentity) != 0;
  const bool document = !identity && (doc_look >= 0.5f || (words & kRecentDocument) != 0);
  if (!f.text.empty() && f.text.size() >= 12) r |= kHasText;
  if (look_at(f, look::app) >= 0.5f) r |= kLooksLikeApp;
  if (look_at(f, look::chat) >= 0.5f) r |= kLooksLikeChat;
  if (look_at(f, look::meme) >= 0.5f) r |= kLooksLikeMeme;
  if (no_camera) r |= kNoCamera;
  if (!f.taken_at) r |= kNoDate;
  if (age_days >= 365) r |= kOverAYear;
  if (ext == "png") r |= kPng;
  if (screen) r |= kScreenSize;
  if (f.rating < 0) r |= kRejected;

  bool screenshot = false, recording = false, downloaded = false, short_clip = false, black = false;
  bool still_silent = false;
  bool saved = false, meme = false;
  bool strong = false;  // one sign that can carry "Likely junk"
  if (still) {
    const bool flag = (pf & kPhotosScreenshot) != 0;
    const bool named = screenshot_name(f.name);
    if (flag) r |= kScreenshotFlag;
    if (named) r |= kScreenshotName;
    const bool sized = screen && !camera &&
                       (screen->weak ? (ext == "png" && no_camera && ui >= 0.5f) : (ext == "png" || no_camera || ui >= 0.5f));
    screenshot = flag || named || sized;
    if (flag) s += 0.6f;
    if (named) s += 0.5f;
    if (screenshot && screen) s += screen->weak ? 0.1f : 0.2f;
    if (screenshot && ext == "png") s += 0.1f;
    if (screenshot && no_camera) s += 0.1f;
    strong = strong || flag || named;
    if (f.pixels && f.pixels->edge > 0) {
      const pixel_measure& m = *f.pixels;
      if (m.dark >= 0.92f || (m.mean < 0.06f && m.spread < 0.05f)) {
        r |= kBlack;
        black = true;
        s += 0.75f;
      } else if (m.spread < 0.02f) {
        r |= kBlank;
        black = true;
        s += 0.55f;
      } else if (m.mean < 0.25f && m.sharp < 40.0f && look_at(f, look::pocket) >= 0.4f) {
        r |= kPocket;
        black = true;
        s += 0.45f;
      }
      if (!black && m.sharp < 15.0f && m.spread > 0.05f) {
        r |= kBlurry;
        s += 0.1f;
      }
      strong = strong || (r & (kBlack | kBlank)) != 0;
    }
    if (!screenshot && !camera && (look_at(f, look::meme) >= 0.5f || ui >= 0.6f) && (r & kHasText)) {
      meme = true;
      s += 0.2f;
    }
  }
  if (clip) {
    const bool flag = (pf & kPhotosScreenRecording) != 0;
    const bool named = recording_name(f.name);
    if (flag) r |= kRecordingFlag;
    if (named) r |= kRecordingName;
    const bool reencoded = lower_ascii(f.software).rfind("lavf", 0) == 0;
    if (reencoded) r |= kReencoded;
    // S6: its moments look like an app or a screen, over the clip's length.
    const bool ui_moments = f.look && ui >= 0.6f;
    if (ui_moments) r |= kLooksLikeScreen;
    recording = flag || named || (screen && !screen->weak && no_camera && !reencoded) ||
                (ui_moments && screen && no_camera && !reencoded);
    if (flag) s += 0.6f;
    if (named) s += 0.5f;
    if (recording && screen && !screen->weak) s += 0.2f;
    strong = strong || flag || named;
    const bool vertical = f.width > 0 && f.height >= f.width * 1.6f;
    if (vertical) r |= kVertical;
    const bool dl_name = downloaded_name(f.name);
    if (dl_name) r |= kDownloadedName;
    const bool handle = word_in(text, "tiktok") || word_in(text, "reels") || word_in(text, "youtube shorts") ||
                        word_in(text, "capcut") || (has(text, "@") && vertical);
    if (handle) r |= kAppHandle;
    downloaded = !recording && !f.live &&
                 (dl_name || (vertical && !camera && (handle || (no_camera && reencoded))));
    if (downloaded) {
      if (dl_name) s += 0.45f;
      if (reencoded) s += 0.25f;
      if (vertical) s += 0.1f;
      if (handle) s += 0.2f;
      if (no_camera) s += 0.1f;
      strong = strong || dl_name || (reencoded && vertical && no_camera);
    }
    // S6: still (all moments alike) and silent (no track, or digital silence).
    // Every moment the picture pass kept still looks like the first, over at
    // least 4 s (sampled once a second or so): nothing changed in it.
    const bool still_clip = f.moments_alike && *f.moments_alike >= 0.93f && f.moments <= 3 && f.duration_ms >= 4000;
    // No sound track is silence only without a camera: a drone or an action
    // camera with its sound off records none by design, and its still shots are
    // no accident. A camera's clip is silent when its track was measured so.
    const bool silent = (f.audio == 0 && !camera) || (f.peak_db && *f.peak_db < -60.0f);
    if (still_clip) r |= kStill;
    if (silent) r |= kSilent;
    if (f.duration_ms > 0 && f.duration_ms < p.short_clip_ms && !f.live) {
      r |= kShortClip;
      short_clip = true;
      s += f.duration_ms < 1000 ? 0.5f : 0.3f;
      strong = strong || f.duration_ms < 1000;
      if (still_clip || silent) {
        r |= kAccidental;
        s += 0.15f;
        strong = true;
      }
    }
    // A still scene filmed for its sound keeps it: only still *and* silent.
    still_silent = still_clip && silent && !recording && !f.live;
    if (still_silent) {
      s += 0.8f;  // nothing to see and nothing to hear: as sure as a black frame
      strong = true;
    }
  }
  if ((still || clip) && !screenshot && !recording) {
    const bool msg = messaging_name(f.name);
    const bool uuid = uuid_name(f.name) && !camera;
    const std::uint32_t long_edge = std::max(f.width, f.height);
    const bool msg_size = still && no_camera &&
                          (long_edge == 1600 || long_edge == 1280 || long_edge == 2560 || long_edge == 2048);
    if (msg) r |= kMessagingName;
    if (uuid) r |= kUuidName;
    if (msg_size) r |= kMessagingSize;
    saved = msg || uuid || (msg_size && !f.taken_at);
    if (saved) {
      // Low on purpose: forwarded photos of real moments look the same.
      if (msg) s += 0.25f;
      if (uuid) s += 0.2f;
      if (msg_size) s += 0.1f;
      if (!f.taken_at) s += 0.05f;
    }
  }
  if (f.rating < 0) {
    s += 0.5f;
    strong = true;
  }
  const bool any =
      screenshot || recording || downloaded || short_clip || still_silent || black || saved || meme || f.rating < 0;
  if (any && age_days >= 365) s += 0.1f;
  v.score = std::clamp(s, 0.0f, 1.0f);
  v.screen = screen ? screen->name : std::string_view();

  // ---- never suggested ---------------------------------------------------------
  std::uint32_t pr = f.decided & (kKept | kLikeKept | kNotRead);
  if (pf & kPhotosFavorite) pr |= kFavourite;
  if (pf & kPhotosInAlbum) pr |= kInAlbum;
  if (pf & kPhotosEdited) pr |= kEdited;
  if (f.rating >= 1) pr |= kRated;
  if (f.labelled) pr |= kLabelled;
  if (f.named_person) pr |= kNamedPerson;
  if (identity) pr |= kIdentity;
  if (document && age_days < p.document_years * 365) pr |= kRecentDocument;
  if (age_days < p.min_age_days) pr |= kTooYoung;

  // ---- piles -------------------------------------------------------------------
  std::uint32_t piles = 0;
  if (screenshot) piles |= bit(age_days >= 365 ? pile::old_screenshots : pile::recent_screenshots);
  if (recording) piles |= bit(pile::screen_recordings);
  if (downloaded) piles |= bit(pile::downloaded_clips);
  if (short_clip) piles |= bit(pile::short_clips);
  if (still_silent) piles |= bit(pile::still_silent_clips);
  if (black) piles |= bit(pile::black_shots);
  if (saved) piles |= bit(pile::saved_from_apps);
  if (meme) piles |= bit(pile::memes_and_apps);
  if (f.rating < 0) piles |= bit(pile::rejected);
  if (document) {
    r |= kDocument;
    piles |= bit(pile::old_documents);  // only past the window: younger is protected above
  }
  // "Likely junk": a high score with a strong sign, and never on a document
  // or on what messaging apps do to real photos alone.
  const std::uint32_t junk_piles =
      piles & ~(bit(pile::old_documents) | bit(pile::saved_from_apps) | p.demoted | bit(pile::likely_junk));
  if (v.score >= p.likely && strong && junk_piles != 0 && !document) piles |= bit(pile::likely_junk);
  // "Keep all like this" for a pile in its place: out of that pile; out of
  // every pile when it was in no other (Likely junk goes with them).
  if (f.kept_piles && piles) {
    const std::uint32_t own = piles & ~bit(pile::likely_junk);
    const std::uint32_t left = own & ~f.kept_piles;
    if (own != 0 && left == 0) {
      pr |= kPileKept;
    } else {
      piles &= ~f.kept_piles;
      if (left == 0) piles &= ~bit(pile::likely_junk);
    }
  }
  v.reasons = r;
  v.protects = pr;
  v.piles = pr ? 0 : piles;
  return v;
}

}  // namespace mv::ai::clearout
