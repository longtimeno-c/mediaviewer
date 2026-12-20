// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Sensitive content (#833): how likely a picture is to be one a person would
// not want on screen unasked, from the CLIP vector Local search already holds.
//
// A head is a small MLP per tower (LAION's CLIP-based-NSFW-Detector, MIT),
// converted by tools/package/sensitive-export.py into one file:
//
//   "MVSHEAD1"  u32 json bytes  json  zero padding to 4  float32 LE weights
//
// json = {"tower", "dim", "layers": [{"op": "norm" | "dense" | "sigmoid" | "clamp", ...}]};
// see that tool for the layer fields. `score` computes exactly its `forward`.
// Nothing here decodes a picture: a backfill over an existing index reads the
// stored vectors alone.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "core/result.h"

namespace mv::ai {

class sensitive_head {
 public:
  // Reads and validates a head file. A file that does not parse, names an
  // unknown op, or whose offsets fall outside its weights is corrupt.
  [[nodiscard]] static result<sensitive_head> open(const std::string& path_utf8);
  [[nodiscard]] static result<sensitive_head> parse(std::span<const std::uint8_t> bytes);

  [[nodiscard]] std::uint32_t dim() const noexcept { return dim_; }
  [[nodiscard]] const std::string& tower() const noexcept { return tower_; }
  [[nodiscard]] bool empty() const noexcept { return layers_.empty(); }
  // The probability (0..1) that the picture with unit vector `v` (dim()
  // floats) is sensitive. Not thread-safe across one object (scratch below).
  [[nodiscard]] float score(std::span<const float> v) const;

 private:
  struct layer {
    enum class op : std::uint8_t { norm, dense, sigmoid, clamp } kind;
    std::uint32_t in = 0, out = 0;
    std::size_t a = 0, b = 0;  // norm: mean, inv_std; dense: W [in][out], bias
    bool relu = false;
  };
  std::string tower_;
  std::uint32_t dim_ = 0;
  std::vector<layer> layers_;
  std::vector<float> w_;
  mutable std::vector<float> x_, y_;
};

// The Sensitivity setting (Settings -> Local search -> Sensitive content).
enum class sensitivity : std::uint32_t { low = 0, standard = 1, high = 2 };
inline constexpr std::uint32_t kSensitivityLevels = 3;

// A tower's thresholds by level (model.json "sensitive": {"levels"}), from
// tools/ai-eval/sensitive-eval.py: a score at or over it is flagged. Low blurs
// least (highest threshold).
struct sensitive_levels {
  std::array<float, kSensitivityLevels> at{0.9f, 0.75f, 0.5f};
  [[nodiscard]] float threshold(sensitivity s) const noexcept {
    return at[std::min<std::uint32_t>(static_cast<std::uint32_t>(s), kSensitivityLevels - 1)];
  }
};

// A clip's moments (or a Live Photo's still and its motion) -> one score: a
// single stray frame must not flag a whole clip, and a short one must not be
// missed. With three or more moments the clip scores min(best, second +
// kClipSecondMargin): flagged when its best moment clears the threshold and a
// second one comes within the margin of it. With one or two, the best.
inline constexpr float kClipSecondMargin = 0.15f;

struct moment_score {
  std::int64_t pts_ms = -1;
  float score = 0;
};

struct asset_score {
  float score = 0;
  std::int64_t pts_ms = -1;  // the best moment's; -1 for a photo
};

[[nodiscard]] asset_score combine_moments(std::span<const moment_score> moments) noexcept;

// What a person said about one picture: it holds over the model whatever it
// scores. Kept by (file name, mtime, size), so a picture moved or re-indexed
// keeps it; never written to the file.
enum class sensitive_mark : std::int32_t { none = -1, not_sensitive = 0, blur = 1 };

[[nodiscard]] constexpr bool is_flagged(float score, float threshold, sensitive_mark mark) noexcept {
  if (mark == sensitive_mark::blur) return true;
  if (mark == sensitive_mark::not_sensitive) return false;
  return score >= threshold;
}

}  // namespace mv::ai
