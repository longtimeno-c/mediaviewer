// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// HDR bracket merge (merge.h). Steps, each measured on real brackets
// (docs/design/29 "Merge"):
//
//  1. Exposures. Each frame's light relative to the others: EXIF first
//     (shutter x ISO / N^2, else the exposure bias), then measured on the
//     aligned pictures (the median ratio where both saw well), chained from
//     the reference outwards so a +-4 EV bracket still overlaps.
//  2. Reference: the frame with the most well-exposed pixels. Moving things
//     come from it.
//  3. Alignment, at <= 1600 px: luminance matched to the reference's
//     exposure, SIFT matches and a RANSAC homography, refined by ECC
//     (correlation, so what is left of the exposure difference does not
//     matter) over the pixels both saw; a frame neither can place stays put
//     (a tripod) unless that is visibly wrong.
//  4. Linear light. A RAW's develop is linear already; a JPEG / HEIC goes
//     through the camera's response, recovered from the bracket itself
//     (Debevec), which is not sRGB's curve.
//  5. Merge: each pixel the weighted mean of the frames' light, weights
//     falling to 0 at clipping and near black and growing with exposure (a
//     longer exposure has less noise). Deghosting: where a frame disagrees
//     with what the frames nearer the reference agreed (by more than noise
//     allows), it is left out there, under a feathered mask.
//  6. Tone map: the light and the detail apart (a guided filter on
//     luminance in stops), the light brought into a picture's range by
//     tone_curve (merge.h), the detail kept, the colour put back by ratio.
//     Not exposure fusion (Mertens), tried first: on real brackets it came
//     out grey and flat, with halos round dark objects. Vivid: more local
//     contrast and colour.

#include <opencv2/calib3d.hpp>
#include <opencv2/features2d.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/photo.hpp>
#include <opencv2/video/tracking.hpp>

#include <algorithm>
#include <cmath>
#include <numeric>

#include "addons/enhance/merge.h"
#include "addons/enhance/merge_cv.h"

namespace mv::enhance::merge {
namespace {

using cvx::step;

constexpr int kAlignEdge = 1600;
// Light under this share of the clip level is too dark to compare.
constexpr float kDarkest = 0.003f;
// A colour balance this far apart is another thing, not noise.
constexpr double kTintApart = 0.12;

struct work {
  std::size_t n = 0;
  int w = 0, h = 0;
  bool raw = false;
  std::vector<double> ev;          // relative EV from EXIF (NaN unknown)
  std::vector<cv::Mat> small_lin;  // linear float RGB at the align scale (unaligned)
  std::vector<cv::Mat> warp;       // 3x3 double: reference coords -> frame coords, at full size
  std::vector<double> gain;        // frame light / reference light
  std::vector<float> clip;         // each frame's clipping level, linear
  std::vector<cv::Mat> ghost;      // per frame at the align scale, 0..1 (empty: none)
  cv::Mat hole;                    // where the reference clipped and no other frame may fill in, 0..1 (empty: none)
  cv::Mat response;                // JPEG / HEIC: 256x1 CV_32FC3, encoded -> linear
  std::size_t ref = 0;
  std::size_t metered = 0;  // the frame the camera metered (bias nearest 0)
  double align_scale = 1;
};

float max3(const cv::Vec3f& v) { return std::max(v[0], std::max(v[1], v[2])); }

// The level a frame clips at: where its brightest pixels pile up (a plateau
// at the top), else full scale.
float clip_level(const cv::Mat& lin_small) {
  double mx = 0;
  std::vector<cv::Mat> ch;
  cv::split(lin_small, ch);
  cv::Mat top = cv::max(ch[0], cv::max(ch[1], ch[2]));
  cv::minMaxLoc(top, nullptr, &mx);
  if (mx <= 0) return 1.0f;
  const double plateau = cv::countNonZero(top > mx * 0.99) / static_cast<double>(top.total());
  return plateau > 0.0005 ? static_cast<float>(mx * 0.96) : 1.0f;
}

// The frame's encoded luminance as if exposed like the reference, 8-bit, for
// alignment, with the pixels worth matching on.
void exposure_matched(const cv::Mat& lin_small, double gain_to_ref, float clip, cv::Mat& out8, cv::Mat& valid) {
  cv::Mat y = cvx::luminance(lin_small);
  std::vector<cv::Mat> ch;
  cv::split(lin_small, ch);
  cv::Mat top = cv::max(ch[0], cv::max(ch[1], ch[2]));
  valid = (top < clip * 0.97f) & (y > clip * 0.004f);
  cv::Mat scaled = y * (1.0 / gain_to_ref);
  cv::Mat enc(scaled.size(), CV_8U);
  scaled.forEach<float>([&](float& v, const int* p) {
    enc.at<std::uint8_t>(p[0], p[1]) =
        static_cast<std::uint8_t>(std::clamp(std::lround(linear_to_srgb(std::clamp(v, 0.0f, 1.0f)) * 255.0f), 0L, 255L));
  });
  valid &= (enc > 3) & (enc < 252);
  out8 = enc;
}

// Reference coords -> frame coords (3x3, the align scale), or empty.
cv::Mat align_pair(const cv::Mat& ref8, const cv::Mat& ref_valid, const cv::Mat& f8, const cv::Mat& f_valid) {
  cv::Mat warp = cv::Mat::eye(3, 3, CV_64F);
  // Features first: they find large hand-held moves that ECC alone would not.
  try {
    cv::Ptr<cv::SIFT> sift = cv::SIFT::create(6000);
    std::vector<cv::KeyPoint> ka, kb;
    cv::Mat da, db;
    cv::Mat ma, mb;
    cv::dilate(ref_valid, ma, cv::Mat());
    cv::dilate(f_valid, mb, cv::Mat());
    sift->detectAndCompute(ref8, ma, ka, da);
    sift->detectAndCompute(f8, mb, kb, db);
    if (ka.size() >= 20 && kb.size() >= 20) {
      cv::BFMatcher bf(cv::NORM_L2);
      std::vector<std::vector<cv::DMatch>> knn;
      bf.knnMatch(da, db, knn, 2);
      std::vector<cv::Point2f> pa, pb;
      for (const auto& m : knn) {
        if (m.size() == 2 && m[0].distance < 0.75f * m[1].distance) {
          pa.push_back(ka[static_cast<std::size_t>(m[0].queryIdx)].pt);
          pb.push_back(kb[static_cast<std::size_t>(m[0].trainIdx)].pt);
        }
      }
      if (pa.size() >= 20) {
        cv::Mat inl;
        cv::Mat hm = cv::findHomography(pa, pb, cv::USAC_MAGSAC, 2.0, inl, 5000, 0.999);
        if (!hm.empty() && cv::countNonZero(inl) >= 20) warp = hm;
      }
    }
  } catch (const cv::Exception&) {
  }
  // ECC on the exposure-matched luminance, coarse then fine, over the pixels
  // both saw and that agree so far: ECC fits every pixel it is given, so
  // something that moved would pull the whole frame with it. A level is kept
  // only where it lines the frames up better.
  cv::Mat warp32;
  warp.convertTo(warp32, CV_32F);
  for (const double s : {0.25, 0.5, 1.0}) {
    cv::Mat a, b, am, bm;
    cv::resize(ref8, a, cv::Size(), s, s, cv::INTER_AREA);
    cv::resize(f8, b, cv::Size(), s, s, cv::INTER_AREA);
    cv::resize(ref_valid, am, a.size(), 0, 0, cv::INTER_NEAREST);
    cv::resize(f_valid, bm, b.size(), 0, 0, cv::INTER_NEAREST);
    if (std::min(a.cols, a.rows) < 64) continue;
    cv::GaussianBlur(a, a, cv::Size(5, 5), 0);
    cv::GaussianBlur(b, b, cv::Size(5, 5), 0);
    const auto residual = [&](const cv::Mat& w, cv::Mat& diff, cv::Mat& seen) {
      cv::Mat bw;
      cv::warpPerspective(b, bw, w, a.size(), cv::INTER_LINEAR | cv::WARP_INVERSE_MAP);
      cv::warpPerspective(bm, seen, w, a.size(), cv::INTER_NEAREST | cv::WARP_INVERSE_MAP);
      seen &= am;
      cv::absdiff(a, bw, diff);
      cv::Mat capped = cv::min(diff, 16);
      return cv::countNonZero(seen) > 400 ? cv::mean(capped, seen)[0] : 1e9;
    };
    cv::Mat w;
    cvx::mat9(scale_homography(cvx::arr9(warp32), s)).convertTo(w, CV_32F);
    try {
      cv::Mat diff, seen;
      const double before = residual(w, diff, seen);
      cv::Mat agree = (diff < 24) & seen;
      cv::erode(agree, agree, cv::Mat(), cv::Point(-1, -1), 2);
      cv::Mat use;  // in the frame's own pixels, as findTransformECC asks
      cv::warpPerspective(agree, use, w, b.size(), cv::INTER_NEAREST);
      if (cv::countNonZero(use) < 1000) continue;
      cv::Mat found = w.clone();
      cv::findTransformECC(a, b, found, cv::MOTION_HOMOGRAPHY,
                           cv::TermCriteria(cv::TermCriteria::COUNT + cv::TermCriteria::EPS, s < 1.0 ? 50 : 15, 1e-5), use,
                           1);
      if (residual(found, diff, seen) < before) {
        cvx::mat9(scale_homography(cvx::arr9(found), 1.0 / s)).convertTo(warp32, CV_32F);
      }
    } catch (const cv::Exception&) {
      // Keep what the coarser level or the features found.
    }
  }
  cv::Mat out;
  warp32.convertTo(out, CV_64F);
  return out;
}

// Warps frame `f` (full size) into the reference's geometry.
cv::Mat warp_full(const cv::Mat& src, const cv::Mat& warp, cv::Size size, int interp) {
  cv::Mat out;
  if (cv::norm(warp - cv::Mat::eye(3, 3, CV_64F)) < 1e-9) return src;
  cv::warpPerspective(src, out, warp, size, interp | cv::WARP_INVERSE_MAP, cv::BORDER_REPLICATE);
  return out;
}

// Debevec's response from the aligned bracket (8-bit), made monotonic and
// normalised so mid-grey (encoded 118) is 0.18-ish linear (only the shape
// matters: the gains are measured afterwards).
cv::Mat recover_response(const std::vector<cv::Mat>& aligned8, const std::vector<double>& times) {
  std::vector<cv::Mat> small;
  for (const cv::Mat& m : aligned8) {
    double s = 1;
    small.push_back(cvx::shrink(m, 1200, s));
  }
  std::vector<float> t;
  for (double v : times) t.push_back(static_cast<float>(v));
  cv::Mat resp;
  cv::Ptr<cv::CalibrateDebevec> cal = cv::createCalibrateDebevec(200, 10.0f, false);
  cal->process(small, resp, t);  // 256 x 1, CV_32FC3
  // Monotonic per channel; a flat 0 at the very bottom is kept.
  for (int c = 0; c < 3; ++c) {
    float last = 0;
    for (int i = 0; i < 256; ++i) {
      float& v = resp.at<cv::Vec3f>(i, 0)[c];
      if (!std::isfinite(v) || v < last) v = last;
      last = v;
    }
  }
  // Scale so encoded 118 (sRGB's 0.18) maps to 0.18 on the green channel.
  const float g = resp.at<cv::Vec3f>(118, 0)[1];
  if (g > 0) resp *= 0.18f / g;
  return resp;
}

cv::Mat apply_response(const cv::Mat& rgb8, const cv::Mat& resp) {
  cv::Mat out(rgb8.size(), CV_32FC3);
  out.forEach<cv::Vec3f>([&](cv::Vec3f& px, const int* p) {
    const cv::Vec3b s = rgb8.at<cv::Vec3b>(p[0], p[1]);
    px = cv::Vec3f(resp.at<cv::Vec3f>(s[0], 0)[0], resp.at<cv::Vec3f>(s[1], 0)[1], resp.at<cv::Vec3f>(s[2], 0)[2]);
  });
  return out;
}

// Ghost masks at the align scale. Frames are visited outward from the
// reference in exposure order; each is compared with the consensus of the
// frames nearer the reference (where both saw well) and, where it agrees,
// adds to it.
// `tint` is each frame's colour balance (red against blue, -1..1): a blue
// thing in front of a brown one of the same brightness moved as well.
void find_ghosts(work& wk, const std::vector<cv::Mat>& rad_small, const std::vector<cv::Mat>& valid_small,
                 const std::vector<cv::Mat>& tint,
                 const std::vector<cv::Mat>& clipped, const std::vector<std::size_t>& order) {
  const std::size_t r_pos =
      static_cast<std::size_t>(std::find(order.begin(), order.end(), wk.ref) - order.begin());
  const cv::Size sz = rad_small[wk.ref].size();
  const int radius = std::max(3, static_cast<int>(std::lround(0.006 * std::max(sz.width, sz.height))));
  const cv::Mat kernel = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(2 * radius + 1, 2 * radius + 1));
  wk.ghost.assign(wk.n, cv::Mat());
  // Where the reference clipped (in any channel), the light is at least what it
  // reads, and where it was black at most the floor: a frame that reads far
  // below the one or above the other shows something else there.
  const float floor = wk.clip[wk.ref] * kDarkest;
  const cv::Mat at_most = rad_small[wk.ref] <= floor;
  const cv::Mat& ref_clipped = clipped[wk.ref];
  // How far some frame still shows each place, 0..1.
  cv::Mat covered;
  cv::Mat(~ref_clipped).convertTo(covered, CV_32F, 1.0 / 255);
  cv::Mat ref_soft;
  cv::GaussianBlur(rad_small[wk.ref], ref_soft, cv::Size(0, 0), 1.5);
  for (const int dir : {-1, +1}) {
    cv::Mat cons = rad_small[wk.ref].clone();
    cv::Mat cons_ok = valid_small[wk.ref].clone();
    cv::Mat cons_tint = tint[wk.ref].clone();
    for (std::ptrdiff_t p = static_cast<std::ptrdiff_t>(r_pos) + dir; p >= 0 && p < static_cast<std::ptrdiff_t>(order.size());
         p += dir) {
      const std::size_t j = order[static_cast<std::size_t>(p)];
      // A clipped frame is compared as well: the dark parts between its clipped
      // ones (print on a bright box) count in the merge. Turning down a clipped
      // pixel by mistake costs nothing.
      cv::Mat both = cons_ok & (valid_small[j] | clipped[j]);
      // Log difference, smoothed so sensor noise does not read as motion.
      cv::Mat a, b, la, lb;
      const double eps = 0.004 / std::max(1e-6, wk.gain[j]) + 0.0005;
      cv::GaussianBlur(cons, a, cv::Size(0, 0), 1.5);
      cv::GaussianBlur(rad_small[j], b, cv::Size(0, 0), 1.5);
      cv::log(a + eps, la);
      cv::log(b + eps, lb);
      cv::Mat diff = cv::abs(la - lb);
      // 0.22 in natural log is a third of a stop: above a well-exposed
      // pixel's noise once smoothed, below nearly anything that moved.
      cv::Mat bad = (diff > 0.22) & both;
      bad |= (cv::abs(cons_tint - tint[j]) > kTintApart) & both;
      bad |= ref_clipped & (b < ref_soft * 0.7f);
      bad |= at_most & valid_small[j] & (b > floor * 3);
      cv::morphologyEx(bad, bad, cv::MORPH_OPEN, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
      // A moved thing agrees with what it hid in places: the gaps between the
      // places it does not are it as well.
      cv::dilate(bad, bad, kernel, cv::Point(-1, -1), 3);
      cv::erode(bad, bad, kernel, cv::Point(-1, -1), 2);
      cv::Mat g;
      bad.convertTo(g, CV_32F, 1.0 / 255);
      cv::GaussianBlur(g, g, cv::Size(0, 0), radius);
      cv::threshold(g * 1.6, g, 1.0, 1.0, cv::THRESH_TRUNC);
      if (cv::countNonZero(bad) > 0) wk.ghost[j] = g;
      cv::Mat sees;
      valid_small[j].convertTo(sees, CV_32F, 1.0 / 255);
      covered = cv::max(covered, sees.mul(1.0f - g));
      // Where this frame agrees and the consensus had nothing, it adds.
      cv::Mat add = valid_small[j] & ~cons_ok & ~bad;
      rad_small[j].copyTo(cons, add);
      tint[j].copyTo(cons_tint, add);
      cons_ok |= add;
    }
  }
  cv::Mat hole = covered < 0.05;
  if (cv::countNonZero(hole) > 0) {
    cv::dilate(hole, hole, cv::Mat(), cv::Point(-1, -1), 2);
    hole.convertTo(wk.hole, CV_32F, 1.0 / 255);
    cv::GaussianBlur(wk.hole, wk.hole, cv::Size(0, 0), 2.0);
  }
}

// The light and the detail, apart: the light (large areas, in stops, found
// with an edge-aware filter so that nothing glows along an edge) is brought
// into a print's range by tone_curve, the detail stays as it was. `rgb` is
// linear at the metered frame's exposure.
cv::Mat tone_map(const cv::Mat& rgb, const std::string& look, const progress_fn& progress, double p0, double p1) {
  const bool vivid = look == "vivid";
  const auto stops_of = [](const cv::Mat& lum) {
    cv::Mat l;
    cv::log(cv::max(lum, 1e-5f), l);
    return cv::Mat(l * (1.0 / std::log(2.0)));
  };
  const cv::Mat y = cvx::luminance(rgb);
  const cv::Mat l = stops_of(y);
  step(progress, p0 + (p1 - p0) * 0.2);
  // A guided filter (He, Sun, Tang) of the stops by themselves, its line fitted
  // on a small copy ("Fast Guided Filter") and applied at full size.
  cv::Mat a, b;
  std::vector<float> light;
  {
    double s = 1;
    const cv::Mat small = stops_of(cvx::luminance(cvx::shrink(rgb, 1024, s)));
    const int radius = std::max(4, std::max(small.cols, small.rows) / 28);
    const cv::Size box(2 * radius + 1, 2 * radius + 1);
    const double soft = 0.6 * 0.6;  // steps under about 0.6 stop are detail
    cv::Mat mean, mean2;
    cv::boxFilter(small, mean, CV_32F, box, cv::Point(-1, -1), true, cv::BORDER_REFLECT);
    cv::boxFilter(small.mul(small), mean2, CV_32F, box, cv::Point(-1, -1), true, cv::BORDER_REFLECT);
    const cv::Mat var = cv::max(mean2 - mean.mul(mean), 0.0f);
    a = var / (var + soft);
    b = mean - a.mul(mean);
    cv::boxFilter(a, a, CV_32F, box, cv::Point(-1, -1), true, cv::BORDER_REFLECT);
    cv::boxFilter(b, b, CV_32F, box, cv::Point(-1, -1), true, cv::BORDER_REFLECT);
    const cv::Mat base = a.mul(small) + b;
    light.assign(base.begin<float>(), base.end<float>());
    cv::resize(a, a, y.size(), 0, 0, cv::INTER_LINEAR);
    cv::resize(b, b, y.size(), 0, 0, cv::INTER_LINEAR);
  }
  step(progress, p0 + (p1 - p0) * 0.5);
  const auto at = [&](double q) {
    const auto it = light.begin() + static_cast<std::ptrdiff_t>(q * static_cast<double>(light.size() - 1));
    std::nth_element(light.begin(), it, light.end());
    return static_cast<double>(*it);
  };
  const tone_curve curve = tone_curve::fit(at(0.01), at(0.5), at(0.995), vivid);
  const float detail = vivid ? 1.3f : 1.08f;
  const float sat = vivid ? 1.15f : 1.0f;
  cv::Mat out(rgb.size(), CV_32FC3);
  out.forEach<cv::Vec3f>([&](cv::Vec3f& px, const int* p) {
    const cv::Vec3f c = rgb.at<cv::Vec3f>(p[0], p[1]);
    const float yl = y.at<float>(p[0], p[1]);
    const float stops = l.at<float>(p[0], p[1]);
    const float base = a.at<float>(p[0], p[1]) * stops + b.at<float>(p[0], p[1]);
    // The detail's own highlights roll off into white rather than clip.
    float target = std::exp2(static_cast<float>(curve.at(base)) + detail * (stops - base));
    if (target > 0.7f) target = 0.7f + 0.3f * (1.0f - std::exp(-(target - 0.7f) / 0.3f));
    if (!(yl > 1e-5f)) {
      px = cv::Vec3f(target, target, target);
      return;
    }
    cv::Vec3f q;
    for (int k = 0; k < 3; ++k) q[k] = target * (1.0f + (std::max(0.0f, c[k] / yl) - 1.0f) * sat);
    // Out of gamut: towards grey at the same luminance, never a hue shift.
    const float mx = std::max(q[0], std::max(q[1], q[2]));
    if (mx > 1.0f) {
      const float t = (1.0f - target) / std::max(1e-6f, mx - target);
      for (int k = 0; k < 3; ++k) q[k] = target + (q[k] - target) * std::clamp(t, 0.0f, 1.0f);
    }
    for (int k = 0; k < 3; ++k) q[k] = std::max(0.0f, q[k]);
    px = q;
  });
  return out;
}

}  // namespace

merged merge_hdr(std::vector<frame>& frames, const hdr_options& opt, const progress_fn& progress, int threads) {
  merged out;
  cv::setNumThreads(std::max(1, threads));
  try {
    work wk;
    wk.n = frames.size();
    if (wk.n < kMinFrames) {
      out.error = "An HDR merge needs at least two photos.";
      return out;
    }
    wk.w = static_cast<int>(frames[0].width);
    wk.h = static_cast<int>(frames[0].height);
    wk.raw = frames[0].is_linear();
    for (const frame& f : frames) {
      if (static_cast<int>(f.width) != wk.w || static_cast<int>(f.height) != wk.h) {
        out.error = "These photos are not the same size, so they are not one bracket.";
        return out;
      }
      if (f.is_linear() != wk.raw) {
        out.error = "Mixing RAW and JPEG frames in one bracket is not supported.";
        return out;
      }
    }
    const cv::Size full(wk.w, wk.h);
    // ---- 1. small linear copies, EXIF exposures --------------------------------
    wk.small_lin.resize(wk.n);
    wk.ev.assign(wk.n, std::nan(""));
    for (std::size_t i = 0; i < wk.n; ++i) {
      cv::Mat small;
      double s = 1;
      if (wk.raw) {
        cv::Mat sm16 = cvx::shrink(cvx::linear_view(frames[i]), kAlignEdge, s);
        sm16.convertTo(small, CV_32F, 1.0 / 65535.0);
      } else {
        cv::Mat sm8 = cvx::shrink(cvx::srgb_view(frames[i]), kAlignEdge, s);
        small = cvx::srgb8_to_linear(sm8);  // sRGB's curve until the response is known
      }
      wk.align_scale = s;
      wk.small_lin[i] = small;
      if (const auto e = relative_ev(frames[i].facts)) wk.ev[i] = *e;
      step(progress, 0.02 + 0.06 * static_cast<double>(i + 1) / static_cast<double>(wk.n));
    }
    // EXIF exposures for all, or measured brightness for all.
    const bool exif = std::none_of(wk.ev.begin(), wk.ev.end(), [](double e) { return std::isnan(e); });
    if (!exif) {
      for (std::size_t i = 0; i < wk.n; ++i) {
        cv::Mat y = cvx::luminance(wk.small_lin[i]);
        cv::Mat ly;
        cv::log(y + 1e-4, ly);
        wk.ev[i] = cv::mean(ly)[0] / std::log(2.0);
      }
    }
    std::vector<std::size_t> order(wk.n);
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return wk.ev[a] < wk.ev[b]; });
    for (std::size_t k = 1; k < order.size(); ++k) {
      if (std::fabs(wk.ev[order[k]] - wk.ev[order[k - 1]]) < 0.2) {
        out.error = "Two of these photos have the same exposure, so they are not one bracket.";
        return out;
      }
    }
    // ---- 2. reference: most well-exposed pixels --------------------------------
    wk.clip.resize(wk.n);
    double best = -1;
    for (std::size_t i = 0; i < wk.n; ++i) {
      wk.clip[i] = wk.raw ? clip_level(wk.small_lin[i]) : srgb_to_linear(250.0f / 255.0f);
      cv::Mat y = cvx::luminance(wk.small_lin[i]);
      const double good = cv::countNonZero((y > wk.clip[i] * 0.02f) & (y < wk.clip[i] * 0.8f)) /
                          static_cast<double>(y.total());
      // Ties go to the middle of the bracket.
      const double mid = std::fabs(static_cast<double>(std::find(order.begin(), order.end(), i) - order.begin()) -
                                   0.5 * static_cast<double>(wk.n - 1));
      const double score = good - 0.01 * mid;
      if (score > best) {
        best = score;
        wk.ref = i;
      }
    }
    // The metered frame: exposure bias nearest 0, else the middle exposure.
    {
      double nearest = 1e9;
      bool any_bias = false;
      for (std::size_t i = 0; i < wk.n; ++i) {
        if (frames[i].facts.has_bias) {
          any_bias = true;
          if (std::fabs(frames[i].facts.bias_ev) < nearest) {
            nearest = std::fabs(frames[i].facts.bias_ev);
            wk.metered = i;
          }
        }
      }
      if (!any_bias) wk.metered = order[order.size() / 2];
    }
    // ---- 3. alignment --------------------------------------------------------------
    wk.gain.assign(wk.n, 1.0);
    for (std::size_t i = 0; i < wk.n; ++i) wk.gain[i] = std::pow(2.0, wk.ev[i] - wk.ev[wk.ref]);
    cv::Mat ref8, ref_valid;
    exposure_matched(wk.small_lin[wk.ref], 1.0, wk.clip[wk.ref], ref8, ref_valid);
    wk.warp.assign(wk.n, cv::Mat::eye(3, 3, CV_64F));
    std::vector<cv::Mat> small_warp(wk.n, cv::Mat::eye(3, 3, CV_64F));
    for (std::size_t i = 0; i < wk.n; ++i) {
      if (i == wk.ref) continue;
      cv::Mat f8, fv;
      exposure_matched(wk.small_lin[i], wk.gain[i], wk.clip[i], f8, fv);
      cv::Mat hw = align_pair(ref8, ref_valid, f8, fv);
      // A move past a fifth of the picture is a failed match, not a hand-held
      // bracket: such a frame stays put.
      if (cvx::corner_shift(hw, ref8.cols, ref8.rows) > 0.2) hw = cv::Mat::eye(3, 3, CV_64F);
      small_warp[i] = hw;
      wk.warp[i] = cvx::mat9(scale_homography(cvx::arr9(hw), 1.0 / wk.align_scale));
      step(progress, 0.08 + 0.22 * static_cast<double>(i + 1) / static_cast<double>(wk.n));
    }
    // ---- 4. linear light for a JPEG / HEIC bracket ---------------------------------
    if (!wk.raw) {
      std::vector<cv::Mat> aligned8;
      std::vector<double> times;
      for (std::size_t i = 0; i < wk.n; ++i) {
        double s = 1;
        cv::Mat sm8 = cvx::shrink(cvx::srgb_view(frames[i]), kAlignEdge, s);
        aligned8.push_back(warp_full(sm8, small_warp[i], sm8.size(), cv::INTER_LINEAR));
        times.push_back(std::pow(2.0, wk.ev[i] - wk.ev[order.front()]));
      }
      wk.response = recover_response(aligned8, times);
      for (std::size_t i = 0; i < wk.n; ++i) wk.small_lin[i] = apply_response(aligned8[i], wk.response);
      // The clip level in the response's units.
      const cv::Vec3f c250 = wk.response.at<cv::Vec3f>(250, 0);
      const float clip = std::min(c250[0], std::min(c250[1], c250[2]));
      for (float& c : wk.clip) c = clip;
    } else {
      for (std::size_t i = 0; i < wk.n; ++i) {
        if (i != wk.ref) wk.small_lin[i] = warp_full(wk.small_lin[i], small_warp[i], wk.small_lin[i].size(), cv::INTER_LINEAR);
      }
    }
    step(progress, 0.34);
    // ---- measured gains, chained outward from the reference -------------------------
    {
      std::vector<cv::Mat> ys(wk.n);
      for (std::size_t i = 0; i < wk.n; ++i) ys[i] = cvx::luminance(wk.small_lin[i]);
      const std::size_t r_pos =
          static_cast<std::size_t>(std::find(order.begin(), order.end(), wk.ref) - order.begin());
      std::vector<double> g(wk.n, 0.0);
      g[wk.ref] = 1.0;
      for (const int dir : {-1, +1}) {
        for (std::ptrdiff_t p = static_cast<std::ptrdiff_t>(r_pos) + dir;
             p >= 0 && p < static_cast<std::ptrdiff_t>(order.size()); p += dir) {
          const std::size_t j = order[static_cast<std::size_t>(p)];
          const std::size_t k = order[static_cast<std::size_t>(p - dir)];
          const cv::Mat a = ys[k].isContinuous() ? ys[k] : ys[k].clone();
          const cv::Mat b = ys[j].isContinuous() ? ys[j] : ys[j].clone();
          const float lo = std::max(wk.clip[k], wk.clip[j]) * 0.01f;
          const float hi = std::min(wk.clip[k], wk.clip[j]) * 0.75f;
          const double ratio = exposure_ratio(std::span<const float>(a.ptr<float>(), a.total()),
                                              std::span<const float>(b.ptr<float>(), b.total()), lo, hi, 500);
          const double exif_ratio = std::pow(2.0, wk.ev[j] - wk.ev[k]);
          // Measured, unless it strays more than a stop from what EXIF says
          // (a moving subject filling the frame).
          double use = ratio > 0 ? ratio : exif_ratio;
          if (exif && ratio > 0 && std::fabs(std::log2(ratio / exif_ratio)) > 1.0) use = exif_ratio;
          g[j] = g[k] * use;
        }
      }
      wk.gain = g;
    }
    // ---- 5a. ghosts ------------------------------------------------------------------
    if (opt.deghost) {
      std::vector<cv::Mat> rad(wk.n), valid(wk.n), clipped(wk.n), tint(wk.n);
      for (std::size_t i = 0; i < wk.n; ++i) {
        cv::Mat y = cvx::luminance(wk.small_lin[i]);
        std::vector<cv::Mat> ch;
        cv::split(wk.small_lin[i], ch);
        cv::Mat top = cv::max(ch[0], cv::max(ch[1], ch[2]));
        valid[i] = (top < wk.clip[i] * 0.85f) & (y > wk.clip[i] * kDarkest);
        clipped[i] = top >= wk.clip[i] * 0.85f;
        rad[i] = y / wk.gain[i];
        cv::Mat apart, sum;
        cv::GaussianBlur(ch[0] - ch[2], apart, cv::Size(0, 0), 2.0);
        cv::GaussianBlur(ch[0] + ch[1] + ch[2], sum, cv::Size(0, 0), 2.0);
        tint[i] = apart / cv::max(sum, 1e-6f);
      }
      find_ghosts(wk, rad, valid, tint, clipped, order);
    }
    step(progress, 0.4);
    // ---- 5b. the merge, one frame at a time at full size ------------------------------
    cv::Mat acc = cv::Mat::zeros(full, CV_32FC3);
    cv::Mat wacc = cv::Mat::zeros(full, CV_32F);
    // Where no frame counts (everything clipped, or black in all): the
    // darkest frame for highlights, the brightest for shadows.
    cv::Mat fallback_dark, fallback_bright;
    for (std::size_t k = 0; k < order.size(); ++k) {
      const std::size_t i = order[k];
      cv::Mat lin;
      if (wk.raw) {
        cv::Mat warped = warp_full(cvx::linear_view(frames[i]), wk.warp[i], full, cv::INTER_LANCZOS4);
        warped.convertTo(lin, CV_32F, 1.0 / 65535.0);
        frames[i].linear.clear();
        frames[i].linear.shrink_to_fit();
      } else {
        cv::Mat warped = warp_full(cvx::srgb_view(frames[i]), wk.warp[i], full, cv::INTER_LANCZOS4);
        lin = apply_response(warped, wk.response);
        frames[i].srgb.clear();
        frames[i].srgb.shrink_to_fit();
      }
      cv::Mat w(full, CV_32F);
      const float clip = wk.clip[i];
      const float g = static_cast<float>(wk.gain[i]);
      lin.forEach<cv::Vec3f>([&](cv::Vec3f& px, const int* p) {
        for (int c = 0; c < 3; ++c) px[c] = std::max(0.0f, px[c]);
        w.at<float>(p[0], p[1]) = linear_weight(max3(px), clip) * g;
      });
      if (!wk.ghost.empty() && !wk.ghost[i].empty()) {
        cv::Mat gm;
        cv::resize(wk.ghost[i], gm, full, 0, 0, cv::INTER_LINEAR);
        w = w.mul(1.0f - gm);
      }
      if (i == wk.ref && !wk.hole.empty()) {
        // Where the others were turned down, the reference fills the hole even
        // where it clipped: a patch of white, never of something that moved.
        cv::Mat gm;
        cv::resize(wk.hole, gm, full, 0, 0, cv::INTER_LINEAR);
        w = cv::max(w, gm * 0.02f);
      }
      cv::Mat rad = lin * (1.0 / wk.gain[i]);
      cv::Mat w3;
      cv::merge(std::vector<cv::Mat>{w, w, w}, w3);
      acc += rad.mul(w3);
      wacc += w;
      if (k == 0) fallback_dark = rad;
      if (k + 1 == order.size()) fallback_bright = rad;
      step(progress, 0.4 + 0.25 * static_cast<double>(k + 1) / static_cast<double>(order.size()));
    }
    // Normalise; fall back where nothing counted.
    const float bright_floor = wk.clip[order.back()] / 2000.0f / static_cast<float>(wk.gain[order.back()]);
    cv::Mat hdr(full, CV_32FC3);
    hdr.forEach<cv::Vec3f>([&](cv::Vec3f& px, const int* p) {
      const float ws = wacc.at<float>(p[0], p[1]);
      if (ws > 1e-6f) {
        px = acc.at<cv::Vec3f>(p[0], p[1]) / ws;
        return;
      }
      const cv::Vec3f b = fallback_bright.at<cv::Vec3f>(p[0], p[1]);
      px = max3(b) < bright_floor * 8 ? b : fallback_dark.at<cv::Vec3f>(p[0], p[1]);
    });
    acc.release();
    wacc.release();
    fallback_dark.release();
    fallback_bright.release();
    // ---- 6. tone map at the metered frame's exposure ----------------------------------
    hdr *= wk.gain[wk.metered];
    cv::Mat toned = tone_map(hdr, opt.look, progress, 0.66, 0.96);
    hdr.release();
    cv::Mat out8 = cvx::linear_to_srgb8(toned);
    out.width = static_cast<std::uint32_t>(out8.cols);
    out.height = static_cast<std::uint32_t>(out8.rows);
    out.channels = 3;
    out.pixels = cvx::bytes_of(out8);
    out.reference = wk.metered;
    std::size_t ghosts = 0;
    for (const cv::Mat& g : wk.ghost) ghosts += g.empty() ? 0 : 1;
    if (opt.deghost && ghosts > 0) out.note = "Moving things were taken from one frame.";
    step(progress, 1.0);
  } catch (const cvx::cancelled&) {
    out = merged{};
  } catch (const cv::Exception& e) {
    out = merged{};
    out.error = "The merge failed inside OpenCV.";
    (void)e;
  } catch (const std::bad_alloc&) {
    out = merged{};
    out.error = "Not enough memory to merge these photos.";
  }
  return out;
}

}  // namespace mv::enhance::merge
