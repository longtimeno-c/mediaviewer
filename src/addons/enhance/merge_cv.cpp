// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/enhance/merge_cv.h"

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>

namespace mv::enhance::merge::cvx {

cv::Mat srgb_view(frame& f) {
  return cv::Mat(static_cast<int>(f.height), static_cast<int>(f.width), CV_8UC3, f.srgb.data());
}

cv::Mat linear_view(frame& f) {
  return cv::Mat(static_cast<int>(f.height), static_cast<int>(f.width), CV_16UC3, f.linear.data());
}

cv::Mat srgb8_to_linear(const cv::Mat& rgb8) {
  cv::Mat lut(1, 256, CV_32F);
  for (int i = 0; i < 256; ++i) lut.at<float>(0, i) = srgb_to_linear(static_cast<float>(i) / 255.0f);
  cv::Mat f;
  rgb8.convertTo(f, CV_32F);
  cv::Mat out(rgb8.size(), CV_32FC3);
  // cv::LUT wants 8-bit input and a same-depth table: map by hand.
  out.forEach<cv::Vec3f>([&](cv::Vec3f& px, const int* pos) {
    const cv::Vec3b& s = rgb8.at<cv::Vec3b>(pos[0], pos[1]);
    px = cv::Vec3f(lut.at<float>(0, s[0]), lut.at<float>(0, s[1]), lut.at<float>(0, s[2]));
  });
  return out;
}

cv::Mat linear_to_srgb8(const cv::Mat& lin, bool dither) {
  // A 4096-entry table over 0..1 (finer than 8 bits needs).
  constexpr int kN = 4096;
  static const std::vector<float> table = [] {
    std::vector<float> t(kN + 1);
    for (int i = 0; i <= kN; ++i) t[static_cast<std::size_t>(i)] = linear_to_srgb(static_cast<float>(i) / kN) * 255.0f;
    return t;
  }();
  cv::Mat out(lin.size(), CV_MAKETYPE(CV_8U, lin.channels()));
  const int ch = lin.channels();
  cv::parallel_for_(cv::Range(0, lin.rows), [&](const cv::Range& r) {
    std::minstd_rand rng(static_cast<unsigned>(r.start * 7919 + 17));
    std::uniform_real_distribution<float> u(-0.5f, 0.5f);
    for (int y = r.start; y < r.end; ++y) {
      const float* s = lin.ptr<float>(y);
      std::uint8_t* d = out.ptr<std::uint8_t>(y);
      for (int x = 0; x < lin.cols * ch; ++x) {
        float v = s[x];
        v = std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
        const float pos = v * kN;
        const int i = std::min(kN - 1, static_cast<int>(pos));
        const float t = pos - static_cast<float>(i);
        float e = table[static_cast<std::size_t>(i)] * (1 - t) + table[static_cast<std::size_t>(i) + 1] * t;
        if (dither) e += u(rng);
        d[x] = static_cast<std::uint8_t>(std::clamp(std::lround(e), 0L, 255L));
      }
    }
  });
  return out;
}

cv::Mat luminance(const cv::Mat& rgb32) {
  cv::Mat y;
  cv::transform(rgb32, y, cv::Matx13f(0.2126f, 0.7152f, 0.0722f));
  return y;
}

cv::Mat shrink(const cv::Mat& m, int edge, double& scale) {
  const int longest = std::max(m.cols, m.rows);
  if (longest <= edge) {
    scale = 1.0;
    return m.clone();
  }
  scale = static_cast<double>(edge) / longest;
  cv::Mat out;
  cv::resize(m, out, cv::Size(std::max(1, static_cast<int>(std::lround(m.cols * scale))),
                              std::max(1, static_cast<int>(std::lround(m.rows * scale)))),
             0, 0, cv::INTER_AREA);
  return out;
}

std::vector<std::uint8_t> bytes_of(const cv::Mat& m8) {
  const std::size_t row = static_cast<std::size_t>(m8.cols) * m8.elemSize();
  std::vector<std::uint8_t> out(row * static_cast<std::size_t>(m8.rows));
  for (int y = 0; y < m8.rows; ++y) std::memcpy(out.data() + row * static_cast<std::size_t>(y), m8.ptr(y), row);
  return out;
}

std::array<double, 9> arr9(const cv::Mat& m) {
  cv::Mat d;
  m.convertTo(d, CV_64F);
  std::array<double, 9> a{};
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) a[static_cast<std::size_t>(r * 3 + c)] = d.at<double>(r, c);
  }
  return a;
}

cv::Mat mat9(const std::array<double, 9>& a) {
  cv::Mat m(3, 3, CV_64F);
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) m.at<double>(r, c) = a[static_cast<std::size_t>(r * 3 + c)];
  }
  return m;
}

double corner_shift(const cv::Mat& h, int w, int hh) {
  const std::array<double, 9> a = arr9(h);
  const double diag = std::hypot(w, hh);
  double worst = 0;
  for (const point p : {point{0, 0}, point{static_cast<double>(w), 0}, point{0, static_cast<double>(hh)},
                        point{static_cast<double>(w), static_cast<double>(hh)}}) {
    const point q = apply(a, p);
    worst = std::max(worst, std::hypot(q.x - p.x, q.y - p.y));
  }
  return diag > 0 ? worst / diag : 0;
}

int pyramid_levels(int w, int h, int top) {
  int levels = 1;
  int s = std::min(w, h);
  while (s / 2 >= top && levels < 14) {
    s /= 2;
    ++levels;
  }
  return levels;
}

std::vector<cv::Mat> gaussian_pyramid(const cv::Mat& m, int levels) {
  std::vector<cv::Mat> g;
  g.reserve(static_cast<std::size_t>(levels));
  g.push_back(m);
  for (int i = 1; i < levels; ++i) {
    cv::Mat d;
    cv::pyrDown(g.back(), d);
    g.push_back(std::move(d));
  }
  return g;
}

std::vector<cv::Mat> laplacian_pyramid(const cv::Mat& m, int levels) {
  std::vector<cv::Mat> g = gaussian_pyramid(m, levels);
  std::vector<cv::Mat> l(g.size());
  for (std::size_t i = 0; i + 1 < g.size(); ++i) {
    cv::Mat up;
    cv::pyrUp(g[i + 1], up, g[i].size());
    l[i] = g[i] - up;
  }
  l.back() = g.back();
  return l;
}

cv::Mat collapse(const std::vector<cv::Mat>& lap) {
  cv::Mat cur = lap.back().clone();
  for (std::size_t i = lap.size() - 1; i-- > 0;) {
    cv::Mat up;
    cv::pyrUp(cur, up, lap[i].size());
    cur = up + lap[i];
  }
  return cur;
}

}  // namespace mv::enhance::merge::cvx

namespace mv::enhance::merge {

bool available() noexcept { return true; }
bool built(kind) noexcept { return true; }

}  // namespace mv::enhance::merge
