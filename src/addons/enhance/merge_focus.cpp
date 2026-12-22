// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Focus stacking (merge.h):
//
//  1. Order: by focus distance when every frame states one, else as taken.
//     The middle frame is the reference.
//  2. Alignment: each frame to its neighbour nearer the reference (ECC,
//     affine, coarse to fine at <= 2000 px), chained, so the scale change
//     focus breathing makes between the nearest and farthest frames is
//     followed step by step; brightness matched to the reference.
//  3. Detail: each frame's Laplacian pyramid; at every level but the
//     coarsest, the frame whose coefficients carry the most local energy (a
//     smoothed square of the luminance coefficient) wins there. The choice
//     maps are median-filtered before any coefficient is taken, so noise in
//     flat areas does not flicker between frames, and a frame gives detail
//     only near where it is in focus (in_focus); the coarsest level is the
//     mean (no frame's blur dominates the tone).
//  4. Crop to what every frame covers.
#include <opencv2/imgproc.hpp>
#include <opencv2/video/tracking.hpp>

#include <algorithm>
#include <cmath>
#include <numeric>

#include "addons/enhance/merge.h"
#include "addons/enhance/merge_cv.h"

namespace mv::enhance::merge {
namespace {

using cvx::step;
constexpr int kAlignEdge = 2000;
// in_focus: pixels a cell, and how far round it looks (of the long edge).
constexpr int kFocusCell = 8;
constexpr double kFocusReach = 0.015;

cv::Mat gray_small(const cv::Mat& rgb8, double& scale) {
  cv::Mat small = cvx::shrink(rgb8, kAlignEdge, scale);
  cv::Mat g;
  cv::cvtColor(small, g, cv::COLOR_RGB2GRAY);
  cv::Mat f;
  g.convertTo(f, CV_32F, 1.0 / 255);
  return f;
}

// Template coords -> input coords, an affine as 3x3 (align scale).
cv::Mat align_affine(const cv::Mat& tmpl, const cv::Mat& input) {
  cv::Mat w = cv::Mat::eye(2, 3, CV_32F);
  for (const double s : {0.125, 0.25, 0.5, 1.0}) {
    cv::Mat a, b;
    if (s < 1.0) {
      cv::resize(tmpl, a, cv::Size(), s, s, cv::INTER_AREA);
      cv::resize(input, b, cv::Size(), s, s, cv::INTER_AREA);
    } else {
      a = tmpl;
      b = input;
    }
    if (std::min(a.cols, a.rows) < 48) continue;
    cv::Mat lw = w.clone();
    lw.at<float>(0, 2) *= static_cast<float>(s);
    lw.at<float>(1, 2) *= static_cast<float>(s);
    try {
      cv::findTransformECC(a, b, lw, cv::MOTION_AFFINE,
                           cv::TermCriteria(cv::TermCriteria::COUNT + cv::TermCriteria::EPS, 100, 1e-6), cv::noArray(), 5);
      lw.at<float>(0, 2) /= static_cast<float>(s);
      lw.at<float>(1, 2) /= static_cast<float>(s);
      w = lw;
    } catch (const cv::Exception&) {
    }
  }
  cv::Mat out = cv::Mat::eye(3, 3, CV_64F);
  for (int r = 0; r < 2; ++r) {
    for (int c = 0; c < 3; ++c) out.at<double>(r, c) = w.at<float>(r, c);
  }
  return out;
}

// Where each frame may give detail (8-bit masks, small). Beside a sharp edge a
// blurred frame carries the same edge spread wide and, with the scale change,
// a little off: in the flat ground there it would win on energy alone and
// leave an echo of the edge for every frame of the stack. So a frame counts
// only near where it is in focus (its fine detail over a wide window is a fair
// share of the best frame's), or where it is plainly the sharpest itself.
std::vector<cv::Mat> in_focus(const std::vector<cv::Mat>& aligned) {
  const std::size_t n = aligned.size();
  std::vector<cv::Mat> fine(n), ok(n);
  cv::Mat floor;
  for (std::size_t k = 0; k < n; ++k) {
    cv::Mat g, f, blurred;
    cv::cvtColor(aligned[k], g, cv::COLOR_RGB2GRAY);
    g.convertTo(f, CV_32F, 1.0 / 255);
    cv::GaussianBlur(f, blurred, cv::Size(0, 0), 2.0);
    f -= blurred;
    f = f.mul(f);
    cv::resize(f, fine[k], cv::Size(std::max(1, f.cols / kFocusCell), std::max(1, f.rows / kFocusCell)), 0, 0, cv::INTER_AREA);
    cv::GaussianBlur(fine[k], fine[k], cv::Size(0, 0), 1.0);
    floor = floor.empty() ? fine[k].clone() : cv::Mat(cv::min(floor, fine[k]));
  }
  // What every frame has there is noise.
  const double sigma = std::max(1.0, kFocusReach * std::max(floor.cols, floor.rows));
  std::vector<cv::Mat> wide(n);
  cv::Mat top, top_wide;
  for (std::size_t k = 0; k < n; ++k) {
    fine[k] -= floor;
    cv::GaussianBlur(fine[k], wide[k], cv::Size(0, 0), sigma);
    top = top.empty() ? fine[k].clone() : cv::Mat(cv::max(top, fine[k]));
    top_wide = top_wide.empty() ? wide[k].clone() : cv::Mat(cv::max(top_wide, wide[k]));
  }
  const cv::Mat real = top > floor;
  for (std::size_t k = 0; k < n; ++k) {
    const cv::Mat near = wide[k] >= top_wide * 0.6, here = (fine[k] >= top * 0.7) & real;
    ok[k] = near | here;
  }
  return ok;
}

bool sane(const cv::Mat& a3, int w, int h) {
  const std::array<double, 6> a{a3.at<double>(0, 0), a3.at<double>(0, 1), a3.at<double>(0, 2),
                                a3.at<double>(1, 0), a3.at<double>(1, 1), a3.at<double>(1, 2)};
  const double s = affine_scale(a);
  return s > 0.8 && s < 1.25 && cvx::corner_shift(a3, w, h) < 0.15;
}

}  // namespace

merged stack_focus(std::vector<frame>& frames, const progress_fn& progress, int threads) {
  merged out;
  cv::setNumThreads(std::max(1, threads));
  try {
    const std::size_t n = frames.size();
    if (n < kMinFrames) {
      out.error = "A focus stack needs at least two photos.";
      return out;
    }
    if (n > 255) {
      out.error = "A focus stack of more than 255 photos is not supported.";
      return out;
    }
    const cv::Size full(static_cast<int>(frames[0].width), static_cast<int>(frames[0].height));
    for (const frame& f : frames) {
      if (static_cast<int>(f.width) != full.width || static_cast<int>(f.height) != full.height) {
        out.error = "These photos are not the same size, so they are not one focus stack.";
        return out;
      }
    }
    // ---- 1. order and reference --------------------------------------------------
    std::vector<std::size_t> order(n);
    std::iota(order.begin(), order.end(), 0);
    const bool known = std::all_of(frames.begin(), frames.end(), [](const frame& f) { return f.facts.focus_m > 0; });
    if (known) {
      std::stable_sort(order.begin(), order.end(),
                       [&](std::size_t a, std::size_t b) { return frames[a].facts.focus_m < frames[b].facts.focus_m; });
    }
    const std::size_t ref_pos = n / 2;
    const std::size_t ref = order[ref_pos];
    // ---- 2. alignment, chained -----------------------------------------------------
    std::vector<cv::Mat> small(n);
    double scale = 1;
    for (std::size_t i = 0; i < n; ++i) {
      small[i] = gray_small(cvx::srgb_view(frames[i]), scale);
      step(progress, 0.02 + 0.08 * static_cast<double>(i + 1) / static_cast<double>(n));
    }
    std::vector<cv::Mat> warp(n, cv::Mat::eye(3, 3, CV_64F));  // reference coords -> frame coords (small)
    std::size_t done = 0, failed = 0;
    for (const int dir : {-1, +1}) {
      for (std::ptrdiff_t p = static_cast<std::ptrdiff_t>(ref_pos) + dir; p >= 0 && p < static_cast<std::ptrdiff_t>(n);
           p += dir) {
        const std::size_t j = order[static_cast<std::size_t>(p)];
        const std::size_t k = order[static_cast<std::size_t>(p - dir)];
        cv::Mat step_w = align_affine(small[k], small[j]);  // k coords -> j coords
        if (!sane(step_w, small[k].cols, small[k].rows)) {
          step_w = cv::Mat::eye(3, 3, CV_64F);
          ++failed;
        }
        warp[j] = step_w * warp[k];
        ++done;
        step(progress, 0.1 + 0.3 * static_cast<double>(done) / static_cast<double>(n - 1));
      }
    }
    if (failed * 2 > n) {
      out.error = "These photos could not be lined up as one focus stack.";
      return out;
    }
    // Brightness matched to the reference, and what each frame covers.
    std::vector<double> gain(n, 1.0);
    cv::Mat cover(small[ref].size(), CV_8U, cv::Scalar::all(255));
    for (std::size_t i = 0; i < n; ++i) {
      cv::Mat m(small[i].size(), CV_8U, cv::Scalar::all(255)), mw, gw;
      cv::warpPerspective(m, mw, warp[i], small[ref].size(), cv::INTER_NEAREST | cv::WARP_INVERSE_MAP,
                          cv::BORDER_CONSTANT, 0);
      cover &= mw;
      if (i == ref) continue;
      cv::warpPerspective(small[i], gw, warp[i], small[ref].size(), cv::INTER_LINEAR | cv::WARP_INVERSE_MAP);
      const double a = cv::mean(small[ref], mw)[0], b = cv::mean(gw, mw)[0];
      if (a > 0.02 && b > 0.02) gain[i] = std::clamp(a / b, 0.8, 1.25);
    }
    small.clear();
    cv::erode(cover, cover, cv::Mat(), cv::Point(-1, -1), 2);
    // ---- 3. aligned frames at full size (8-bit: the sources are) --------------------
    std::vector<cv::Mat> aligned(n);
    for (std::size_t k = 0; k < n; ++k) {
      const std::size_t i = order[k];
      cv::Mat src = cvx::srgb_view(frames[i]);
      const cv::Mat w = cvx::mat9(scale_homography(cvx::arr9(warp[i]), 1.0 / scale));
      cv::Mat dst;
      if (cv::norm(w - cv::Mat::eye(3, 3, CV_64F)) < 1e-9) {
        dst = src.clone();
      } else {
        cv::warpPerspective(src, dst, w, full, cv::INTER_LANCZOS4 | cv::WARP_INVERSE_MAP, cv::BORDER_REPLICATE);
      }
      if (gain[i] != 1.0) dst.convertTo(dst, -1, gain[i]);
      aligned[k] = dst;
      frames[i].srgb.clear();
      frames[i].srgb.shrink_to_fit();
      step(progress, 0.4 + 0.15 * static_cast<double>(k + 1) / static_cast<double>(n));
    }
    // ---- 4. choice maps -----------------------------------------------------------------
    const int levels = cvx::pyramid_levels(full.width, full.height, 32);
    std::vector<cv::Mat> best(static_cast<std::size_t>(levels - 1)), choice(static_cast<std::size_t>(levels - 1));
    const auto pyramid_of = [&](const cv::Mat& m8) {
      cv::Mat f;
      m8.convertTo(f, CV_32F, 1.0 / 255);
      return cvx::laplacian_pyramid(f, levels);
    };
    const auto energy = [](const cv::Mat& lap3) {
      cv::Mat y = cvx::luminance(lap3);
      cv::Mat e = y.mul(y);
      cv::GaussianBlur(e, e, cv::Size(0, 0), 1.5);
      return e;
    };
    const std::vector<cv::Mat> focus = in_focus(aligned);
    for (std::size_t k = 0; k < n; ++k) {
      std::vector<cv::Mat> lap = pyramid_of(aligned[k]);
      for (int l = 0; l + 1 < levels; ++l) {
        cv::Mat e = energy(lap[static_cast<std::size_t>(l)]);
        cv::Mat may;
        cv::resize(focus[k], may, e.size(), 0, 0, cv::INTER_LINEAR);
        e.setTo(-1.0, may < 128);
        cv::Mat& b = best[static_cast<std::size_t>(l)];
        cv::Mat& c = choice[static_cast<std::size_t>(l)];
        if (b.empty()) {
          b = e.clone();
          c = cv::Mat::zeros(e.size(), CV_8U);
          continue;
        }
        const cv::Mat win = e > b;
        e.copyTo(b, win);
        c.setTo(cv::Scalar::all(static_cast<double>(k)), win);
      }
      step(progress, 0.55 + 0.15 * static_cast<double>(k + 1) / static_cast<double>(n));
    }
    best.clear();
    for (cv::Mat& c : choice) cv::medianBlur(c, c, 5);
    // ---- 5. fuse ----------------------------------------------------------------------------
    std::vector<cv::Mat> fused(static_cast<std::size_t>(levels));
    for (std::size_t k = 0; k < n; ++k) {
      std::vector<cv::Mat> lap = pyramid_of(aligned[k]);
      aligned[k].release();
      for (int l = 0; l < levels; ++l) {
        const auto li = static_cast<std::size_t>(l);
        if (fused[li].empty()) fused[li] = cv::Mat::zeros(lap[li].size(), lap[li].type());
        if (l + 1 == levels) {
          fused[li] += lap[li] * (1.0 / static_cast<double>(n));
        } else {
          lap[li].copyTo(fused[li], choice[li] == static_cast<int>(k));
        }
      }
      step(progress, 0.7 + 0.25 * static_cast<double>(k + 1) / static_cast<double>(n));
    }
    choice.clear();
    cv::Mat result = cvx::collapse(fused);
    fused.clear();
    cv::Mat result8;
    result.convertTo(result8, CV_8U, 255.0);
    result.release();
    // ---- 6. crop to what every frame covers ---------------------------------------------------
    cv::Mat cover_full;
    cv::resize(cover, cover_full, full, 0, 0, cv::INTER_NEAREST);
    if (!cover_full.isContinuous()) cover_full = cover_full.clone();
    double s2 = 1;
    cv::Mat cs = cvx::shrink(cover_full, 1200, s2);
    cv::Mat bin = cs > 250;
    if (!bin.isContinuous()) bin = bin.clone();
    const rect r = largest_rectangle(std::span<const std::uint8_t>(bin.ptr<std::uint8_t>(), bin.total()), bin.cols, bin.rows);
    cv::Rect keep(0, 0, full.width, full.height);
    if (r.w > 0 && r.h > 0) {
      keep = cv::Rect(static_cast<int>(std::ceil(r.x / s2)) + 1, static_cast<int>(std::ceil(r.y / s2)) + 1,
                      static_cast<int>(std::floor(r.w / s2)) - 2, static_cast<int>(std::floor(r.h / s2)) - 2);
      keep &= cv::Rect(0, 0, full.width, full.height);
    }
    const cv::Mat cropped = result8(keep).clone();
    out.width = static_cast<std::uint32_t>(cropped.cols);
    out.height = static_cast<std::uint32_t>(cropped.rows);
    out.channels = 3;
    out.pixels = cvx::bytes_of(cropped);
    out.reference = ref;
    if (failed > 0) {
      out.note = std::to_string(failed) + (failed == 1 ? " photo" : " photos") +
                 " could not be lined up and were used as taken.";
    }
    step(progress, 1.0);
  } catch (const cvx::cancelled&) {
    out = merged{};
  } catch (const cv::Exception&) {
    out = merged{};
    out.error = "The focus stack failed inside OpenCV.";
  } catch (const std::bad_alloc&) {
    out = merged{};
    out.error = "Not enough memory to stack these photos.";
  }
  return out;
}

}  // namespace mv::enhance::merge
