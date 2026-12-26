// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #832 Clear-out, S1: which photos and clips are likely junk, in named piles
// with the reasons for each, and which are never suggested. Rules a person can
// read, not a trained score: each pile is a fixed rule over facts the index
// holds (S0's signals, the tags, the text read off the picture, the picture
// tower's vector), and a fixed weighted score orders each pile and fills
// "Likely junk". Pure: no I/O, no model, no clock; [any thread].
//
// The owner's calls (2026-12-14, #832): nothing younger than 30 days; receipts
// and documents protected for 7 years, identity documents always; "short
// clips" means downloaded TikToks, Reels and Shorts, with accidental clips
// under 3 s a pile of their own.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "addons/ai/index_db.h"
#include "addons/ai/pixel_stats.h"

namespace mv::ai::clearout {

// The piles, in the order the summary lists them.
enum class pile : std::uint8_t {
  likely_junk,         // a high score with at least one strong sign
  old_screenshots,     // a screenshot over a year old
  recent_screenshots,  // a screenshot 30 days to a year old
  screen_recordings,
  downloaded_clips,    // TikTok, Reels, Shorts and the like saved to the library
  short_clips,         // accidental: under policy::short_clip_ms
  black_shots,         // black, blank or in a pocket
  saved_from_apps,     // WhatsApp, Telegram, Messenger, … : never "Likely junk" on this alone
  memes_and_apps,      // looks like a meme, an app or a chat, with text on it
  rejected,            // marked reject (X) in MediaViewer
  old_documents,       // receipts, tickets, documents past the 7 years: opt-in, never pre-selected
  still_silent_clips,  // #832 S6: nothing moves and nothing is heard
  count
};
inline constexpr std::size_t kPiles = static_cast<std::size_t>(pile::count);
[[nodiscard]] std::string_view pile_id(pile p) noexcept;
[[nodiscard]] std::optional<pile> pile_from_id(std::string_view id) noexcept;
[[nodiscard]] constexpr std::uint32_t bit(pile p) noexcept { return 1u << static_cast<unsigned>(p); }

// Why an item is never suggested. Checked before any pile, and again before
// anything is binned (S3): one may have been favourited meanwhile.
enum protect : std::uint32_t {
  kFavourite = 1u << 0,       // a favourite in Photos
  kRated = 1u << 1,           // rated 1..5 in MediaViewer
  kLabelled = 1u << 2,        // a colour label in MediaViewer
  kInAlbum = 1u << 3,         // in an album the person made
  kNamedPerson = 1u << 4,     // a person People knows by name is in it
  kIdentity = 1u << 5,        // a passport, identity card, licence: always
  kRecentDocument = 1u << 6,  // a receipt, invoice, ticket or document inside policy::document_years
  kEdited = 1u << 7,          // edited in Photos
  kTooYoung = 1u << 8,        // younger than policy::min_age_days
  kKept = 1u << 9,            // the person said keep (clearout.db)
  kPileKept = 1u << 10,       // "keep all like this": this pile, in this place
  kLikeKept = 1u << 11,       // "keep all like this": close to an example kept
  // Not known yet, so not suggested (fail closed): a file whose rating and
  // label are unread, a Photos item whose flags are unread, a still the
  // picture tower cannot check for an identity document, a candidate with
  // no vector to compare with the examples kept.
  kNotRead = 1u << 12,
};
[[nodiscard]] std::string_view protect_id(std::uint32_t one_bit) noexcept;

// What the rules saw, for the reason chips. One bit each.
enum reason : std::uint64_t {
  kScreenshotFlag = 1ull << 0,   // Photos says it is a screenshot
  kScreenshotName = 1ull << 1,   // "Screenshot 2024-…", "Bildschirmfoto …", …
  kScreenSize = 1ull << 2,       // exactly a phone's, tablet's or computer's screen
  kPng = 1ull << 3,
  kNoCamera = 1ull << 4,         // no camera make or model in the file
  kRecordingFlag = 1ull << 5,    // Photos says it is a screen recording
  kRecordingName = 1ull << 6,    // "Screen Recording …", "RPReplay_Final…", …
  kShortClip = 1ull << 7,        // under policy::short_clip_ms
  kVertical = 1ull << 8,         // a clip at least 1.6 times taller than wide
  kReencoded = 1ull << 9,        // written by FFmpeg (Lavf): saved from an app or a site
  kDownloadedName = 1ull << 10,  // "snaptik_…", "…tiktok…", a 19-digit id, …
  kAppHandle = 1ull << 11,       // "TikTok", "@name", "Reels" read off it
  kBlack = 1ull << 12,           // nearly all black
  kBlank = 1ull << 13,           // one flat tone
  kPocket = 1ull << 14,          // dark, little detail, and looks like the inside of a pocket
  kBlurry = 1ull << 15,          // little fine detail (never alone in "Likely junk")
  kMessagingName = 1ull << 16,   // "IMG-20230101-WA0001", "WhatsApp Image …", …
  kMessagingSize = 1ull << 17,   // a long edge messaging apps resize to, no camera
  kNoDate = 1ull << 18,          // no date taken
  kLooksLikeApp = 1ull << 19,    // the picture tower: an app's screen
  kLooksLikeChat = 1ull << 20,   // a chat conversation
  kLooksLikeMeme = 1ull << 21,   // a meme with captions
  kHasText = 1ull << 22,         // words were read off it
  kOverAYear = 1ull << 23,
  kRejected = 1ull << 24,        // marked reject in MediaViewer
  kDocument = 1ull << 25,        // a receipt, ticket or document (old_documents)
  kUuidName = 1ull << 26,        // a name like 3F2504E0-4F89-…: saved from an app
  kStill = 1ull << 27,           // #832 S6: a clip whose moments all look the same
  kSilent = 1ull << 28,          // no sound track, or nothing louder than -60 dBFS
  kAccidental = 1ull << 29,      // short and silent: started by mistake
  kLooksLikeScreen = 1ull << 30, // its moments look like an app or a screen
};
[[nodiscard]] std::string_view reason_id(std::uint64_t one_bit) noexcept;

// What the picture tower says it looks like: a probability over a fixed set of
// descriptions (looks_prompts), summed by kind. Empty: no vector, or no tower.
enum class look : std::uint8_t {
  photo,     // the camera photographs: people, a landscape, food, a pet, …
  app,       // an app's screen, a web page, a computer desktop
  chat,      // a chat conversation
  meme,      // a meme, a caption over a picture
  receipt,   // a receipt or an invoice
  identity,  // a passport, an identity card, a driving licence
  ticket,    // a boarding pass, a ticket, a QR code
  document,  // a page of a document, a form, a letter
  pocket,    // the inside of a pocket, a dark blurry accident
  count
};
inline constexpr std::size_t kLooks = static_cast<std::size_t>(look::count);
using looks = std::array<float, kLooks>;

struct looks_prompt {
  look kind;
  std::string_view text;
};
// The descriptions the tower embeds once per tower. Several per kind: a
// zero-shot softmax over all of them, summed per kind.
[[nodiscard]] std::span<const looks_prompt> looks_prompts() noexcept;
// CLIP's logit scale over cosine scores (the towers here are trained at 100).
inline constexpr float kLooksScale = 100.0f;
// `scores[i]` is the cosine of the picture with looks_prompts()[i].
[[nodiscard]] looks looks_of(std::span<const float> scores) noexcept;

struct facts {
  asset_kind kind = asset_kind::photo;
  std::string_view name;      // the file's own name (a Photos item's name as shot), any case
  std::int64_t bytes = 0;
  std::uint32_t width = 0;    // as shown; 0 unknown
  std::uint32_t height = 0;
  int audio = -1;             // a clip's sound track: 1 yes, 0 none, -1 unknown
  std::string_view software;  // the writing software or encoder
  // Camera make or model in the file: nullopt where the source does not say
  // (the Photos library's listing), so "no camera" is never guessed.
  std::optional<bool> camera;
  std::optional<std::int64_t> taken_at;
  std::int64_t mtime = 0;
  int rating = 0;             // 1..5, -1 rejected, 0 none
  bool labelled = false;
  std::optional<std::uint32_t> photos_flags;  // photos_flag bits, for a Photos item
  std::int64_t duration_ms = 0;
  bool live = false;          // a Live Photo still (its motion is no clip)
  std::optional<pixel_measure> pixels;
  std::string_view text;      // words read off it (OCR), any case
  std::optional<looks> look;  // a clip's: over its moments (their mean)
  // #832 S6: for a clip whose frames were read to the end, its kept moments
  // (the picture pass keeps a frame only when it differs from the last kept)
  // and the least alike of them to the first (cosine); its loudest sample
  // (dBFS) when the sound was read whole.
  std::size_t moments = 0;
  std::optional<float> moments_alike;
  std::optional<float> peak_db;
  bool named_person = false;
  std::uint32_t decided = 0;  // kKept / kLikeKept / kNotRead from the engine
  std::uint32_t kept_piles = 0;  // pile bits "keep all like this" covers in its place
};

struct policy {
  std::int64_t now = 0;                // unix seconds
  std::int64_t min_age_days = 30;
  std::int64_t short_clip_ms = 3000;
  std::int64_t document_years = 7;
  float likely = 0.8f;                 // "Likely junk" from this score
  // S8: piles the person keeps most of (demoted, below): shown last, and never
  // enough on their own for "Likely junk".
  std::uint32_t demoted = 0;
};

// S8: a pile is demoted once it has at least kRateMinDecided decisions and
// fewer than kRateBar of them were bins (#832 §4: every named pile >= 85 %).
inline constexpr std::int64_t kRateMinDecided = 20;
inline constexpr double kRateBar = 0.85;
[[nodiscard]] constexpr bool demoted_by(std::int64_t bins, std::int64_t keeps) noexcept {
  return bins + keeps >= kRateMinDecided && static_cast<double>(bins) < kRateBar * static_cast<double>(bins + keeps);
}

struct verdict {
  std::uint32_t protects = 0;  // protect bits; non-zero: in no pile
  std::uint64_t reasons = 0;
  std::uint32_t piles = 0;     // pile bits
  float score = 0;             // 0..1: most obviously junk first
  std::string_view screen;     // the device whose screen size it has ("iPhone 15"), else empty
  [[nodiscard]] bool in(pile p) const noexcept { return (piles & bit(p)) != 0; }
};

[[nodiscard]] verdict judge(const facts& f, const policy& p);

// Pieces of the rules, exposed for their tests.
[[nodiscard]] std::string_view screen_of(std::uint32_t width, std::uint32_t height) noexcept;
[[nodiscard]] bool screenshot_name(std::string_view name) noexcept;
[[nodiscard]] bool recording_name(std::string_view name) noexcept;
[[nodiscard]] bool messaging_name(std::string_view name) noexcept;
[[nodiscard]] bool downloaded_name(std::string_view name) noexcept;
[[nodiscard]] bool uuid_name(std::string_view name) noexcept;
// Words that make it a document to keep: kIdentity (always) or a receipt,
// invoice or ticket (kRecentDocument while young). 0 for neither.
[[nodiscard]] std::uint32_t document_words(std::string_view text) noexcept;

}  // namespace mv::ai::clearout
