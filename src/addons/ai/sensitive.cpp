// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/ai/sensitive.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>

#include "core/json.h"

namespace mv::ai {
namespace {

constexpr char kMagic[8] = {'M', 'V', 'S', 'H', 'E', 'A', 'D', '1'};
constexpr std::size_t kMaxWeights = 64u << 20;  // floats: far above H/14's 5.5 M
constexpr std::uint32_t kMaxWidth = 8192;

std::uint32_t le32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

}  // namespace

result<sensitive_head> sensitive_head::open(const std::string& path_utf8) {
  std::ifstream in(std::filesystem::path(std::u8string(path_utf8.begin(), path_utf8.end())), std::ios::binary);
  if (!in) return err(status::not_found);
  std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return parse(bytes);
}

result<sensitive_head> sensitive_head::parse(std::span<const std::uint8_t> b) {
  if (b.size() < 12 || std::memcmp(b.data(), kMagic, 8) != 0) return err(status::corrupt);
  const std::uint32_t n = le32(b.data() + 8);
  if (n > b.size() - 12) return err(status::corrupt);
  const auto doc = json::parse(std::string_view(reinterpret_cast<const char*>(b.data() + 12), n), 8);
  if (!doc || doc->k != json::kind::object) return err(status::corrupt);
  std::size_t at = 12 + n;
  at += (4 - at % 4) % 4;
  if (at > b.size() || (b.size() - at) % 4 != 0 || (b.size() - at) / 4 > kMaxWeights) return err(status::corrupt);
  sensitive_head h;
  h.w_.resize((b.size() - at) / 4);
  for (std::size_t i = 0; i < h.w_.size(); ++i) {
    const std::uint32_t u = le32(b.data() + at + 4 * i);
    std::memcpy(&h.w_[i], &u, 4);
  }
  if (const std::string* t = doc->str("tower")) h.tower_ = *t;
  const auto dim = doc->integer("dim");
  const json::value* layers = doc->find("layers");
  if (!dim || *dim <= 0 || *dim > kMaxWidth || !layers || layers->k != json::kind::array || layers->a.empty()) {
    return err(status::corrupt);
  }
  h.dim_ = static_cast<std::uint32_t>(*dim);
  std::uint32_t width = h.dim_;  // what flows into the next layer
  const auto span_ok = [&](std::int64_t off, std::uint64_t count) {
    return off >= 0 && static_cast<std::uint64_t>(off) <= h.w_.size() &&
           count <= h.w_.size() - static_cast<std::uint64_t>(off);
  };
  bool ended = false;
  for (const json::value& l : layers->a) {
    const std::string* op = l.str("op");
    if (!op || ended) return err(status::corrupt);
    layer x{};
    if (*op == "norm") {
      const auto nn = l.integer("n"), mean = l.integer("mean"), inv = l.integer("inv_std");
      if (!nn || !mean || !inv || *nn != width || !span_ok(*mean, width) || !span_ok(*inv, width)) {
        return err(status::corrupt);
      }
      x.kind = layer::op::norm;
      x.in = x.out = width;
      x.a = static_cast<std::size_t>(*mean);
      x.b = static_cast<std::size_t>(*inv);
    } else if (*op == "dense") {
      const auto in = l.integer("in"), out = l.integer("out"), w = l.integer("w"), bias = l.integer("b");
      if (!in || !out || !w || !bias || *in != width || *out <= 0 || *out > kMaxWidth ||
          !span_ok(*w, static_cast<std::uint64_t>(*in) * static_cast<std::uint64_t>(*out)) ||
          !span_ok(*bias, static_cast<std::uint64_t>(*out))) {
        return err(status::corrupt);
      }
      x.kind = layer::op::dense;
      x.in = width;
      x.out = static_cast<std::uint32_t>(*out);
      x.a = static_cast<std::size_t>(*w);
      x.b = static_cast<std::size_t>(*bias);
      x.relu = l.boolean("relu").value_or(false);
      width = x.out;
    } else if (*op == "sigmoid" || *op == "clamp") {
      // The end: a probability (the Keras heads) or a score already 0..1 (H/14).
      x.kind = *op == "sigmoid" ? layer::op::sigmoid : layer::op::clamp;
      x.in = x.out = width;
      ended = true;
    } else {
      return err(status::unsupported_format);
    }
    h.layers_.push_back(x);
  }
  // One score out, through a sigmoid or a clamp.
  if (!ended || width != 1) return err(status::corrupt);
  return h;
}

float sensitive_head::score(std::span<const float> v) const {
  if (layers_.empty() || v.size() != dim_) return 0;
  x_.assign(v.begin(), v.end());
  for (const layer& l : layers_) {
    switch (l.kind) {
      case layer::op::norm:
        for (std::uint32_t i = 0; i < l.in; ++i) x_[i] = (x_[i] - w_[l.a + i]) * w_[l.b + i];
        break;
      case layer::op::dense: {
        y_.assign(w_.begin() + static_cast<std::ptrdiff_t>(l.b),
                  w_.begin() + static_cast<std::ptrdiff_t>(l.b + l.out));
        // W is row-major [in][out]: each input adds its row (contiguous reads).
        for (std::uint32_t i = 0; i < l.in; ++i) {
          const float xi = x_[i];
          if (xi == 0) continue;
          const float* row = w_.data() + l.a + static_cast<std::size_t>(i) * l.out;
          for (std::uint32_t o = 0; o < l.out; ++o) y_[o] += xi * row[o];
        }
        if (l.relu) {
          for (float& y : y_) y = std::max(y, 0.0f);
        }
        x_.swap(y_);
        break;
      }
      case layer::op::sigmoid:
        for (std::uint32_t i = 0; i < l.in; ++i) x_[i] = 1.0f / (1.0f + std::exp(-x_[i]));
        break;
      case layer::op::clamp:
        break;  // the clamp below

    }
  }
  return x_.empty() ? 0 : std::clamp(x_[0], 0.0f, 1.0f);
}

asset_score combine_moments(std::span<const moment_score> m) noexcept {
  asset_score out;
  if (m.empty()) return out;
  std::size_t best = 0;
  for (std::size_t i = 1; i < m.size(); ++i) {
    if (m[i].score > m[best].score) best = i;
  }
  out.pts_ms = m[best].pts_ms;
  out.score = m[best].score;
  if (m.size() >= 3) {
    float second = -1;
    for (std::size_t i = 0; i < m.size(); ++i) {
      if (i != best) second = std::max(second, m[i].score);
    }
    out.score = std::min(out.score, second + kClipSecondMargin);
  }
  return out;
}

}  // namespace mv::ai
