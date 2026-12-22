// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Panorama stitch (merge.h), on OpenCV's stitching pipeline used piece by
// piece (as its stitching_detailed sample does) so each step is ours to
// choose:
//
//  1. Features: SIFT at about 0.6 MP a frame.
//  2. Matching: every pair (multi-row needs it) up to 25 frames, else each
//     frame with its 10 neighbours; the largest connected set is kept and
//     the rest named as left out.
//  3. Cameras: homography-based estimate, then ray bundle adjustment of
//     focal length, principal point and rotation; wave correction levels
//     the horizon (its direction detected from the cameras).
//  4. Projection, from the cameras' spread: cylindrical for a single row
//     under about 65 degrees tall (verticals stay straight); spherical for
//     several rows or anything taller (merge_math.cpp choose_projection).
//  5. Seams at 0.25 MP: per-channel block gain compensation (auto exposure
//     and vignetting between frames), graph-cut seams on colour and
//     gradient, so a seam runs where the frames agree.
//  6. Compose at full size (scaled down only to stay inside 100 MP and
//     16384 px), multiband blending with bands from the overlap width.
//  7. Crop to the largest rectangle inside the stitched area, or keep the
//     full canvas with transparent edges.
#include <opencv2/calib3d.hpp>
#include <opencv2/imgproc/detail/gcgraph.hpp>
#include <opencv2/features2d.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/stitching/detail/autocalib.hpp>
#include <opencv2/stitching/detail/blenders.hpp>
#include <opencv2/stitching/detail/camera.hpp>
#include <opencv2/stitching/detail/exposure_compensate.hpp>
#include <opencv2/stitching/detail/matchers.hpp>
#include <opencv2/stitching/detail/motion_estimators.hpp>
#include <opencv2/stitching/detail/seam_finders.hpp>
#include <opencv2/stitching/detail/util.hpp>
#include <opencv2/stitching/detail/warpers.hpp>
#include <opencv2/stitching/warpers.hpp>

#include <algorithm>
#include <cmath>
#include <numeric>

#include "addons/enhance/merge.h"
#include "addons/enhance/merge_cv.h"

namespace mv::enhance::merge {
namespace {

using cvx::step;
namespace cd = cv::detail;

constexpr double kWorkMegapix = 0.6;
constexpr double kSeamMegapix = 0.25;
constexpr double kConfThresh = 1.0;

double scale_for(cv::Size s, double megapix) {
  const double area = static_cast<double>(s.area());
  return area <= megapix * 1e6 ? 1.0 : std::sqrt(megapix * 1e6 / area);
}

cv::Mat resized(const cv::Mat& m, double s) {
  if (s == 1.0) return m;
  cv::Mat out;
  cv::resize(m, out, cv::Size(), s, s, s < 1 ? cv::INTER_AREA : cv::INTER_LINEAR);
  return out;
}

struct spread {
  double yaw = 0, pitch = 0;
  bool multi_row = false;
};

// The cameras' yaw and pitch extents, each frame's own field of view
// included, and whether the frames make more than one row.
spread spread_of(const std::vector<cd::CameraParams>& cams, const std::vector<cv::Size>& sizes) {
  spread s;
  std::vector<double> yaws, pitches;
  double hfov = 0, vfov = 0;
  for (std::size_t i = 0; i < cams.size(); ++i) {
    cv::Mat R;
    cams[i].R.convertTo(R, CV_64F);
    const double x = R.at<double>(0, 2), y = R.at<double>(1, 2), z = R.at<double>(2, 2);
    yaws.push_back(std::atan2(x, z));
    pitches.push_back(std::atan2(y, std::hypot(x, z)));
    const double f = cams[i].focal;
    if (f > 0) {
      hfov = std::max(hfov, 2 * std::atan(sizes[i].width / (2 * f)));
      vfov = std::max(vfov, 2 * std::atan(sizes[i].height / (2 * f * cams[i].aspect)));
    }
  }
  // Yaw on a circle: the extent is the circle less its largest empty gap.
  std::sort(yaws.begin(), yaws.end());
  double gap = yaws.empty() ? 0 : (yaws.front() + 2 * CV_PI) - yaws.back();
  for (std::size_t i = 1; i < yaws.size(); ++i) gap = std::max(gap, yaws[i] - yaws[i - 1]);
  s.yaw = std::min(2 * CV_PI, 2 * CV_PI - gap + hfov);
  const auto [lo, hi] = std::minmax_element(pitches.begin(), pitches.end());
  const double pitch_spread = pitches.empty() ? 0 : *hi - *lo;
  s.pitch = pitch_spread + vfov;
  s.multi_row = vfov > 0 && pitch_spread > 0.5 * vfov;
  return s;
}

// The largest rectangle wholly inside `mask` (255 inside), found on a copy
// at most 1200 px long and made exact at full size.
cv::Rect crop_rect(const cv::Mat& mask) {
  double s = 1;
  cv::Mat small = cvx::shrink(mask, 1200, s);
  cv::Mat bin = small > 250;  // a cell only when fully inside
  cv::erode(bin, bin, cv::Mat());
  if (!bin.isContinuous()) bin = bin.clone();
  const rect r = largest_rectangle(std::span<const std::uint8_t>(bin.ptr<std::uint8_t>(), bin.total()), bin.cols, bin.rows);
  if (r.w <= 0 || r.h <= 0) return {};
  cv::Rect full(static_cast<int>(std::ceil(r.x / s)), static_cast<int>(std::ceil(r.y / s)),
                static_cast<int>(std::floor(r.w / s)), static_cast<int>(std::floor(r.h / s)));
  full &= cv::Rect(0, 0, mask.cols, mask.rows);
  // Shrink until no empty pixel is left inside (the small copy rounds).
  for (int guard = 0; guard < 64 && full.width > 2 && full.height > 2; ++guard) {
    const cv::Mat inside = mask(full);
    if (cv::countNonZero(inside == 0) == 0) break;
    // Which edges still touch the outside: pull those in by one pixel.
    bool moved = false;
    if (cv::countNonZero(inside.row(0) == 0) > 0) { ++full.y; --full.height; moved = true; }
    if (cv::countNonZero(inside.row(inside.rows - 1) == 0) > 0) { --full.height; moved = true; }
    if (cv::countNonZero(inside.col(0) == 0) > 0) { ++full.x; --full.width; moved = true; }
    if (cv::countNonZero(inside.col(inside.cols - 1) == 0) > 0) { --full.width; moved = true; }
    if (!moved) {
      full.x += 1;
      full.y += 1;
      full.width -= 2;
      full.height -= 2;
    }
  }
  return full;
}

// The gain solve is dense, over every block of every frame, so its time grows
// with the cube of their number: blocks of 32 px for a few frames, larger ones
// for many, kept under this many in all.
constexpr double kMaxGainBlocks = 900;

// cut_seams' first pass: its size in pixels, and the band each side of its
// seam that the second pass decides again, in the first pass's pixels.
constexpr double kCoarseCut = 12'000;
constexpr int kCutBand = 4;

int gain_block(const std::vector<cv::Size>& sizes) {
  double area = 0;
  for (const cv::Size& z : sizes) area += static_cast<double>(z.width) * z.height;
  return std::max(32, static_cast<int>(std::ceil(std::sqrt(area / kMaxGainBlocks))));
}

// Who keeps a pixel two frames may share.
enum : uchar { kNobody = 0, kFrameA = 1, kFrameB = 2, kOpen = 3 };

// Settles every kOpen pixel of `owner` by the cheapest cut between the pixels
// only A has and those only B has: where the two agree, or along an edge of
// the scene, which hides it (the colour difference over the gradient, as
// OpenCV's COST_COLOR_GRAD). Not cd::GraphCutSeamFinder: its max-flow runs on
// floats, whose rounding can keep it finding ever smaller paths (a 12-photo
// set never ended). Whole numbers always end.
void cut_open(const cv::Mat& a, const cv::Mat& b, cv::Mat& owner) {
  const int w = owner.cols, h = owner.rows;
  cv::Mat node(h, w, CV_32S, cv::Scalar::all(-1));
  int count = 0;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      if (owner.at<uchar>(y, x) == kOpen) node.at<int>(y, x) = count++;
    }
  }
  if (count == 0) return;
  const auto squares = [](const cv::Mat& v) {
    cv::Mat sq, one;
    cv::multiply(v, v, sq);
    cv::transform(sq, one, cv::Matx13f(1, 1, 1));
    return one;
  };
  cv::Mat gx, gy;
  {
    cv::Mat g, t;
    cv::Sobel(a, g, CV_32F, 1, 0);
    cv::Sobel(b, t, CV_32F, 1, 0);
    gx = squares(g) + squares(t);
    cv::Sobel(a, g, CV_32F, 0, 1);
    cv::Sobel(b, t, CV_32F, 0, 1);
    gy = squares(g) + squares(t);
  }
  const cv::Mat apart = squares(a - b);
  using weight = long long;
  constexpr weight kSure = 100'000'000;
  cv::detail::GCGraph<weight> graph;
  graph.create(static_cast<unsigned>(count) + 2, static_cast<unsigned>(count) * 4 + 2);
  for (int i = 0; i < count; ++i) graph.addVtx();
  {  // The graph refuses to run without an edge (only lone pixels open).
    const int u = graph.addVtx(), v = graph.addVtx();
    graph.addEdges(u, v, 0, 0);
  }
  const auto price = [&](int y0, int x0, int y1, int x1, const cv::Mat& grad) {
    const float d = apart.at<float>(y0, x0) + apart.at<float>(y1, x1);
    const float g = grad.at<float>(y0, x0) + grad.at<float>(y1, x1) + 1.0f;
    return static_cast<weight>(std::min(100.0f * (d / g + 1.0f), 1e6f));
  };
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const int here = node.at<int>(y, x);
      if (here < 0) continue;
      if (x + 1 < w && node.at<int>(y, x + 1) >= 0) {
        const weight c = price(y, x, y, x + 1, gx);
        graph.addEdges(here, node.at<int>(y, x + 1), c, c);
      }
      if (y + 1 < h && node.at<int>(y + 1, x) >= 0) {
        const weight c = price(y, x, y + 1, x, gy);
        graph.addEdges(here, node.at<int>(y + 1, x), c, c);
      }
      weight to_a = 0, to_b = 0;
      const auto beside = [&](int yy, int xx) {
        if (yy < 0 || xx < 0 || yy >= h || xx >= w) return;
        const uchar o = owner.at<uchar>(yy, xx);
        if (o == kFrameA) to_a = kSure;
        if (o == kFrameB) to_b = kSure;
      };
      beside(y, x - 1);
      beside(y, x + 1);
      beside(y - 1, x);
      beside(y + 1, x);
      if (to_a != 0 || to_b != 0) graph.addTermWeights(here, to_a, to_b);
    }
  }
  graph.maxFlow();
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const int here = node.at<int>(y, x);
      if (here >= 0) owner.at<uchar>(y, x) = graph.inSourceSegment(here) ? kFrameA : kFrameB;
    }
  }
}

// A cut for each pair of frames that still share pixels, the nearest pairs
// first, so that in the end each pixel of the canvas comes from one frame.
void cut_seams(const std::vector<cv::Mat>& images, const std::vector<cv::Point>& corners, std::vector<cv::UMat>& masks,
               const progress_fn& progress, double from, double to) {
  struct pair {
    std::size_t a, b;
    double apart;
  };
  const std::size_t m = images.size();
  const auto box = [&](std::size_t i) { return cv::Rect(corners[i], images[i].size()); };
  std::vector<pair> pairs;
  for (std::size_t a = 0; a < m; ++a) {
    for (std::size_t b = a + 1; b < m; ++b) {
      const cv::Rect ra = box(a), rb = box(b);
      if ((ra & rb).empty()) continue;
      pairs.push_back({a, b, std::hypot(ra.x + ra.width / 2.0 - rb.x - rb.width / 2.0,
                                        ra.y + ra.height / 2.0 - rb.y - rb.height / 2.0)});
    }
  }
  std::sort(pairs.begin(), pairs.end(), [](const pair& x, const pair& y) { return x.apart < y.apart; });
  std::vector<cv::Mat> own(m);
  for (std::size_t i = 0; i < m; ++i) masks[i].copyTo(own[i]);
  for (std::size_t k = 0; k < pairs.size(); ++k) {
    step(progress, from + (to - from) * static_cast<double>(k) / static_cast<double>(pairs.size()));
    const std::size_t a = pairs[k].a, b = pairs[k].b;
    const cv::Rect both = box(a) & box(b);
    cv::Rect part = cv::boundingRect(own[a](both - corners[a]) & own[b](both - corners[b]));
    if (part.empty()) continue;
    part += both.tl();
    // Both frames over the shared part and one pixel round it, nothing where
    // a frame does not reach.
    const cv::Rect area(part.x - 1, part.y - 1, part.width + 2, part.height + 2);
    const auto over = [&](const cv::Mat& from_mat, std::size_t i) {
      cv::Mat out(area.size(), from_mat.type(), cv::Scalar::all(0));
      const cv::Rect r = area & box(i);
      from_mat(r - corners[i]).copyTo(out(r - area.tl()));
      return out;
    };
    const cv::Mat ia = over(images[a], a), ib = over(images[b], b);
    const cv::Mat ma = over(own[a], a) != 0, mb = over(own[b], b) != 0;
    const auto owners = [](const cv::Mat& has_a, const cv::Mat& has_b) {
      return cv::Mat((has_a & kFrameA) | (has_b & kFrameB));  // both: kOpen
    };
    cv::Mat owner = owners(ma, mb);
    // First at about kCoarseCut pixels, then again at this size in a band
    // around that seam: flow over a whole large overlap is slow.
    const double shrink = std::sqrt(kCoarseCut / static_cast<double>(area.area()));
    if (shrink < 0.7) {
      const cv::Size z(std::max(3, cvRound(area.width * shrink)), std::max(3, cvRound(area.height * shrink)));
      cv::Mat sa, sb, coarse;
      cv::resize(ia, sa, z, 0, 0, cv::INTER_AREA);
      cv::resize(ib, sb, z, 0, 0, cv::INTER_AREA);
      cv::resize(owner, coarse, z, 0, 0, cv::INTER_NEAREST);
      cut_open(sa, sb, coarse);
      const cv::Mat band = cv::getStructuringElement(cv::MORPH_ELLIPSE, {2 * kCutBand + 1, 2 * kCutBand + 1});
      cv::Mat near_a, near_b;
      cv::dilate(coarse == kFrameA, near_a, band);
      cv::dilate(coarse == kFrameB, near_b, band);
      cv::resize(near_a, near_a, area.size(), 0, 0, cv::INTER_NEAREST);
      cv::resize(near_b, near_b, area.size(), 0, 0, cv::INTER_NEAREST);
      const cv::Mat open = owner == kOpen;
      owner.setTo(kFrameA, open & near_a & ~near_b);
      owner.setTo(kFrameB, open & near_b & ~near_a);
    }
    cut_open(ia, ib, owner);
    const cv::Rect in = part - area.tl();
    own[a](part - corners[a]).setTo(0, owner(in) == kFrameB);
    own[b](part - corners[b]).setTo(0, owner(in) == kFrameA);
  }
  for (std::size_t i = 0; i < m; ++i) own[i].copyTo(masks[i]);
}

}  // namespace

merged stitch(std::vector<frame>& frames, const pano_options& opt, const progress_fn& progress, int threads) {
  merged out;
  cv::setNumThreads(std::max(1, threads));
  try {
    const std::size_t n = frames.size();
    if (n < kMinFrames) {
      out.error = "A panorama needs at least two photos.";
      return out;
    }
    std::vector<cv::Mat> full(n);
    std::vector<cv::Size> full_sizes(n);
    for (std::size_t i = 0; i < n; ++i) {
      full[i] = cvx::srgb_view(frames[i]);
      full_sizes[i] = full[i].size();
    }
    // ---- 1. features -----------------------------------------------------------------
    const double work_scale = scale_for(full_sizes[0], kWorkMegapix);
    const double seam_scale = scale_for(full_sizes[0], kSeamMegapix);
    const double seam_work_aspect = seam_scale / work_scale;
    std::vector<cd::ImageFeatures> features(n);
    std::vector<cv::Mat> seam_imgs(n);
    cv::Ptr<cv::Feature2D> finder = cv::SIFT::create(4000);
    for (std::size_t i = 0; i < n; ++i) {
      cv::Mat work = resized(full[i], work_scale);
      cd::computeImageFeatures(finder, work, features[i]);
      features[i].img_idx = static_cast<int>(i);
      seam_imgs[i] = resized(full[i], seam_scale).clone();
      step(progress, 0.02 + 0.18 * static_cast<double>(i + 1) / static_cast<double>(n));
    }
    // ---- 2. matching -------------------------------------------------------------------
    std::vector<cd::MatchesInfo> pairwise;
    {
      cv::Ptr<cd::FeaturesMatcher> matcher;
      if (n <= 25) matcher = cv::makePtr<cd::BestOf2NearestMatcher>(false, 0.65f);
      else matcher = cv::makePtr<cd::BestOf2NearestRangeMatcher>(10, false, 0.65f);
      (*matcher)(features, pairwise);
      matcher->collectGarbage();
    }
    step(progress, 0.32);
    std::vector<int> keep = cd::leaveBiggestComponent(features, pairwise, static_cast<float>(kConfThresh));
    if (keep.size() < kMinFrames) {
      out.error = "These photos do not overlap enough to stitch.";
      return out;
    }
    {
      std::vector<bool> kept(n, false);
      for (const int k : keep) kept[static_cast<std::size_t>(k)] = true;
      for (std::size_t i = 0; i < n; ++i) {
        if (!kept[i]) out.left_out.push_back(i);
      }
      std::vector<cv::Mat> f2, s2;
      std::vector<cv::Size> z2;
      for (const int k : keep) {
        f2.push_back(full[static_cast<std::size_t>(k)]);
        s2.push_back(seam_imgs[static_cast<std::size_t>(k)]);
        z2.push_back(full_sizes[static_cast<std::size_t>(k)]);
      }
      full.swap(f2);
      seam_imgs.swap(s2);
      full_sizes.swap(z2);
    }
    const std::size_t m = keep.size();
    // ---- 3. cameras ----------------------------------------------------------------------
    std::vector<cd::CameraParams> cams;
    {
      cd::HomographyBasedEstimator estimator;
      if (!estimator(features, pairwise, cams)) {
        out.error = "Could not work out how these photos fit together.";
        return out;
      }
      for (auto& c : cams) {
        cv::Mat R;
        c.R.convertTo(R, CV_32F);
        c.R = R;
      }
      cv::Ptr<cd::BundleAdjusterBase> adjuster = cv::makePtr<cd::BundleAdjusterRay>();
      adjuster->setConfThresh(kConfThresh);
      cv::Mat_<uchar> refine = cv::Mat::zeros(3, 3, CV_8U);
      refine(0, 0) = refine(0, 1) = refine(0, 2) = refine(1, 1) = refine(1, 2) = 1;
      adjuster->setRefinementMask(refine);
      if (!(*adjuster)(features, pairwise, cams)) {
        out.error = "Could not work out how these photos fit together.";
        return out;
      }
      std::vector<cv::Mat> rmats;
      for (const auto& c : cams) rmats.push_back(c.R.clone());
      cd::waveCorrect(rmats, cd::autoDetectWaveCorrectKind(rmats));
      for (std::size_t i = 0; i < m; ++i) cams[i].R = rmats[i];
    }
    features.clear();
    pairwise.clear();
    step(progress, 0.42);
    std::vector<double> focals;
    for (const auto& c : cams) focals.push_back(c.focal);
    std::sort(focals.begin(), focals.end());
    double warped_scale = focals.size() % 2 == 1 ? focals[focals.size() / 2]
                                                 : 0.5 * (focals[focals.size() / 2 - 1] + focals[focals.size() / 2]);
    // ---- 4. projection --------------------------------------------------------------------
    std::vector<cv::Size> work_sizes;
    for (const auto& z : full_sizes) {
      work_sizes.emplace_back(static_cast<int>(std::lround(z.width * work_scale)),
                              static_cast<int>(std::lround(z.height * work_scale)));
    }
    const spread sp = spread_of(cams, work_sizes);
    const projection proj = choose_projection(sp.yaw, sp.pitch, sp.multi_row);
    cv::Ptr<cv::WarperCreator> creator;
    if (proj == projection::spherical) creator = cv::makePtr<cv::SphericalWarper>();
    else creator = cv::makePtr<cv::CylindricalWarper>();
    // ---- 5. seams -------------------------------------------------------------------------
    std::vector<cv::Point> corners(m);
    std::vector<cv::UMat> masks_warped(m), images_warped(m);
    std::vector<cv::Size> sizes(m);
    {
      cv::Ptr<cd::RotationWarper> warper = creator->create(static_cast<float>(warped_scale * seam_work_aspect));
      for (std::size_t i = 0; i < m; ++i) {
        cv::Mat_<float> K;
        cams[i].K().convertTo(K, CV_32F);
        const float swa = static_cast<float>(seam_work_aspect);
        K(0, 0) *= swa;
        K(0, 2) *= swa;
        K(1, 1) *= swa;
        K(1, 2) *= swa;
        corners[i] = warper->warp(seam_imgs[i], K, cams[i].R, cv::INTER_LINEAR, cv::BORDER_REFLECT, images_warped[i]);
        sizes[i] = images_warped[i].size();
        cv::Mat mask(seam_imgs[i].size(), CV_8U, cv::Scalar::all(255));
        warper->warp(mask, K, cams[i].R, cv::INTER_NEAREST, cv::BORDER_CONSTANT, masks_warped[i]);
      }
    }
    seam_imgs.clear();
    step(progress, 0.44);
    // Per-channel gains in blocks, fed twice (OpenCV's default kind).
    const int block = gain_block(sizes);
    cv::Ptr<cd::ExposureCompensator> comp = cv::makePtr<cd::BlocksChannelsCompensator>(block, block, 2);
    comp->feed(corners, images_warped, masks_warped);
    step(progress, 0.5);
    {
      // Seams on the pictures as they will be joined: gains applied, so that a
      // difference in exposure is not mistaken for one in the scene.
      std::vector<cv::Mat> images_f(m);
      for (std::size_t i = 0; i < m; ++i) {
        comp->apply(static_cast<int>(i), corners[i], images_warped[i], masks_warped[i]);
        images_warped[i].getMat(cv::ACCESS_READ).convertTo(images_f[i], CV_32F);
      }
      cut_seams(images_f, corners, masks_warped, progress, 0.5, 0.6);
    }
    images_warped.clear();
    step(progress, 0.6);
    // ---- 6. compose -------------------------------------------------------------------------
    // Full size, unless the result would pass the caps.
    double compose_scale = 1.0;
    {
      const double aspect = 1.0 / work_scale;
      cv::Ptr<cd::RotationWarper> warper = creator->create(static_cast<float>(warped_scale * aspect));
      std::vector<cv::Point> c(m);
      std::vector<cv::Size> z(m);
      for (std::size_t i = 0; i < m; ++i) {
        cd::CameraParams cam = cams[i];
        cam.focal *= aspect;
        cam.ppx *= aspect;
        cam.ppy *= aspect;
        cv::Mat K;
        cam.K().convertTo(K, CV_32F);
        const cv::Rect roi = warper->warpRoi(full_sizes[i], K, cam.R);
        c[i] = roi.tl();
        z[i] = roi.size();
      }
      const cv::Rect all = cd::resultRoi(c, z);
      const double area = static_cast<double>(all.width) * all.height;
      if (area > static_cast<double>(opt.max_pixels)) compose_scale = std::sqrt(static_cast<double>(opt.max_pixels) / area);
      const int edge = std::max(all.width, all.height);
      if (edge > static_cast<int>(opt.max_edge)) compose_scale = std::min(compose_scale, static_cast<double>(opt.max_edge) / edge);
      compose_scale *= 0.995;  // rounding headroom
      if (compose_scale >= 0.995) compose_scale = 1.0;
    }
    const double compose_work_aspect = compose_scale / work_scale;
    warped_scale *= compose_work_aspect;
    cv::Ptr<cd::RotationWarper> warper = creator->create(static_cast<float>(warped_scale));
    for (std::size_t i = 0; i < m; ++i) {
      cams[i].focal *= compose_work_aspect;
      cams[i].ppx *= compose_work_aspect;
      cams[i].ppy *= compose_work_aspect;
      cv::Size sz = full_sizes[i];
      if (compose_scale != 1.0) {
        sz = cv::Size(static_cast<int>(std::lround(sz.width * compose_scale)),
                      static_cast<int>(std::lround(sz.height * compose_scale)));
      }
      cv::Mat K;
      cams[i].K().convertTo(K, CV_32F);
      const cv::Rect roi = warper->warpRoi(sz, K, cams[i].R);
      corners[i] = roi.tl();
      sizes[i] = roi.size();
    }
    cv::Ptr<cd::Blender> blender;
    for (std::size_t i = 0; i < m; ++i) {
      cv::Mat img = compose_scale != 1.0 ? resized(full[i], compose_scale) : full[i];
      cv::Mat K;
      cams[i].K().convertTo(K, CV_32F);
      cv::Mat img_warped, mask_warped;
      warper->warp(img, K, cams[i].R, cv::INTER_LANCZOS4, cv::BORDER_REFLECT, img_warped);
      cv::Mat mask(img.size(), CV_8U, cv::Scalar::all(255));
      warper->warp(mask, K, cams[i].R, cv::INTER_NEAREST, cv::BORDER_CONSTANT, mask_warped);
      img.release();
      comp->apply(static_cast<int>(i), corners[i], img_warped, mask_warped);
      cv::Mat img_s;
      img_warped.convertTo(img_s, CV_16S);
      img_warped.release();
      cv::Mat dilated, seam_mask;
      cv::dilate(masks_warped[i], dilated, cv::Mat());
      cv::resize(dilated, seam_mask, mask_warped.size(), 0, 0, cv::INTER_LINEAR_EXACT);
      mask_warped = seam_mask & mask_warped;
      if (!blender) {
        cv::Ptr<cd::MultiBandBlender> mb = cv::makePtr<cd::MultiBandBlender>(false);
        const cv::Size dst = cd::resultRoi(corners, sizes).size();
        const float blend_width = std::sqrt(static_cast<float>(dst.area())) * 5.0f / 100.0f;
        mb->setNumBands(static_cast<int>(std::ceil(std::log(blend_width) / std::log(2.0)) - 1.0));
        blender = mb;
        blender->prepare(corners, sizes);
      }
      blender->feed(img_s, mask_warped, corners[i]);
      // The frame's own pixels are no longer needed.
      const std::size_t src = static_cast<std::size_t>(keep[i]);
      frames[src].srgb.clear();
      frames[src].srgb.shrink_to_fit();
      full[i].release();
      step(progress, 0.6 + 0.3 * static_cast<double>(i + 1) / static_cast<double>(m));
    }
    cv::Mat result, result_mask;
    blender->blend(result, result_mask);
    blender.release();
    cv::Mat result8;
    result.convertTo(result8, CV_8U);
    result.release();
    step(progress, 0.94);
    // ---- 7. crop -------------------------------------------------------------------------------
    if (opt.keep_canvas) {
      const cv::Rect box = cv::boundingRect(result_mask);
      cv::Mat rgba;
      std::vector<cv::Mat> ch;
      cv::split(result8(box), ch);
      ch.push_back(result_mask(box).clone());
      cv::merge(ch, rgba);
      // Transparent pixels carry no colour (a PNG compresses them to nothing).
      rgba.setTo(cv::Scalar::all(0), result_mask(box) == 0);
      out.channels = 4;
      out.width = static_cast<std::uint32_t>(rgba.cols);
      out.height = static_cast<std::uint32_t>(rgba.rows);
      out.pixels = cvx::bytes_of(rgba);
    } else {
      const cv::Rect r = crop_rect(result_mask);
      if (r.width < 16 || r.height < 16) {
        out.error = "The stitched picture has no rectangle inside it to keep; try keeping the full canvas.";
        return out;
      }
      const cv::Mat cropped = result8(r).clone();
      out.channels = 3;
      out.width = static_cast<std::uint32_t>(cropped.cols);
      out.height = static_cast<std::uint32_t>(cropped.rows);
      out.pixels = cvx::bytes_of(cropped);
    }
    out.reference = static_cast<std::size_t>(keep[m / 2]);
    if (!out.left_out.empty()) {
      out.note = std::to_string(out.left_out.size()) + " of " + std::to_string(n) +
                 (out.left_out.size() == 1 ? " photo did" : " photos did") + " not overlap the rest and " +
                 (out.left_out.size() == 1 ? "was" : "were") + " left out.";
    }
    if (compose_scale < 1.0) {
      if (!out.note.empty()) out.note += " ";
      out.note += "Made smaller to stay within 100 megapixels.";
    }
    step(progress, 1.0);
  } catch (const cvx::cancelled&) {
    out = merged{};
  } catch (const cv::Exception&) {
    out = merged{};
    out.error = "The stitch failed inside OpenCV.";
  } catch (const std::bad_alloc&) {
    out = merged{};
    out.error = "Not enough memory to stitch these photos.";
  }
  return out;
}

pair_overlap measure_overlap(frame& a, frame& b) {
  pair_overlap out;
  if (a.srgb.empty() || b.srgb.empty()) return out;
  try {
    cv::Mat ga, gb;
    cv::cvtColor(cvx::srgb_view(a), ga, cv::COLOR_RGB2GRAY);
    cv::cvtColor(cvx::srgb_view(b), gb, cv::COLOR_RGB2GRAY);
    cv::Ptr<cv::SIFT> sift = cv::SIFT::create(1500);
    std::vector<cv::KeyPoint> ka, kb;
    cv::Mat da, db;
    sift->detectAndCompute(ga, cv::noArray(), ka, da);
    sift->detectAndCompute(gb, cv::noArray(), kb, db);
    if (ka.size() < 12 || kb.size() < 12) return out;
    cv::BFMatcher bf(cv::NORM_L2);
    std::vector<std::vector<cv::DMatch>> knn;
    bf.knnMatch(da, db, knn, 2);
    std::vector<cv::Point2f> pa, pb;
    for (const auto& m : knn) {
      if (m.size() == 2 && m[0].distance < 0.7f * m[1].distance) {
        pa.push_back(ka[static_cast<std::size_t>(m[0].queryIdx)].pt);
        pb.push_back(kb[static_cast<std::size_t>(m[0].trainIdx)].pt);
      }
    }
    if (pa.size() < 12) return out;
    cv::Mat inl;
    const cv::Mat h = cv::findHomography(pa, pb, cv::USAC_MAGSAC, 3.0, inl, 2000, 0.995);  // a -> b
    if (h.empty() || cv::countNonZero(inl) < 12) return out;
    // The share of A that lands inside B, on a grid.
    const int n = 24;
    int inside = 0;
    for (int y = 0; y < n; ++y) {
      for (int x = 0; x < n; ++x) {
        const double px = (x + 0.5) * ga.cols / n, py = (y + 0.5) * ga.rows / n;
        const double w = h.at<double>(2, 0) * px + h.at<double>(2, 1) * py + h.at<double>(2, 2);
        if (!(w > 1e-9)) continue;
        const double qx = (h.at<double>(0, 0) * px + h.at<double>(0, 1) * py + h.at<double>(0, 2)) / w;
        const double qy = (h.at<double>(1, 0) * px + h.at<double>(1, 1) * py + h.at<double>(1, 2)) / w;
        if (qx >= 0 && qy >= 0 && qx < gb.cols && qy < gb.rows) ++inside;
      }
    }
    out.covered = static_cast<double>(inside) / (n * n);
    // How far A's centre moves, as a share of the frame.
    const double cx = ga.cols / 2.0, cy = ga.rows / 2.0;
    const double w = h.at<double>(2, 0) * cx + h.at<double>(2, 1) * cy + h.at<double>(2, 2);
    if (!(w > 1e-9)) return out;
    const double qx = (h.at<double>(0, 0) * cx + h.at<double>(0, 1) * cy + h.at<double>(0, 2)) / w;
    const double qy = (h.at<double>(1, 0) * cx + h.at<double>(1, 1) * cy + h.at<double>(1, 2)) / w;
    out.shift = std::max(std::abs(qx - gb.cols / 2.0) / gb.cols, std::abs(qy - gb.rows / 2.0) / gb.rows);
    out.matched = true;
  } catch (const cv::Exception&) {
    return {};
  }
  return out;
}

}  // namespace mv::enhance::merge
