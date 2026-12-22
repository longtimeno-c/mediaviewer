// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Enhance's merge tools (docs/design/29 "Merge"): the runner's side. Which
// photos go together (find_merge, on the engine's estimate thread), and the
// run that reads them as shot, merges them (merge.h) and writes one new photo
// beside the first source, carrying its metadata and naming the others.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <set>

#include "addons/enhance/merge.h"
#include "addons/enhance/runner.h"

namespace mv::enhance {
namespace {

namespace fs = std::filesystem;

std::string utf8_of(const fs::path& p) {
  const std::u8string u = p.u8string();
  return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

fs::path path_of(const std::string& utf8) {
  return fs::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// A still the merge tools read: a camera's JPEG, HEIC, TIFF, PNG or RAW.
bool still_name(const std::string& name) {
  const std::size_t dot = name.rfind('.');
  if (dot == std::string::npos || name.empty() || name[0] == '.') return false;
  static const std::set<std::string> kExt = {"jpg", "jpeg", "heic", "heif", "hif", "tif", "tiff", "png", "webp"};
  return kExt.count(lower(name.substr(dot + 1))) != 0 || merge::is_raw_name(name);
}

// The files beside `path`, by name: cameras number their files in the order
// they took them.
std::vector<std::string> folder_stills(const std::string& path) {
  std::vector<std::string> out;
  std::error_code ec;
  const fs::path self = path_of(path);
  for (fs::directory_iterator it(self.parent_path(), fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec)) continue;
    const std::string name = utf8_of(it->path().filename());
    if (still_name(name)) out.push_back(utf8_of(it->path()));
    if (out.size() > 20000) break;  // a folder that big is not searched further
  }
  std::sort(out.begin(), out.end());
  return out;
}

const char* suffix_of(merge::kind k) {
  switch (k) {
    case merge::kind::panorama: return "pano";
    case merge::kind::focus: return "focus";
    case merge::kind::hdr: break;
  }
  return "hdr";
}

// Reads the facts of a few photos.
class tag_reader {
 public:
  explicit tag_reader(const run_port& port) : port_(port) {}
  std::optional<merge::shot> shot_of(const std::string& path) {
    if (const auto it = cache_.find(path); it != cache_.end()) return it->second;
    std::optional<merge::shot> s;
    if (port_.tags) {
      if (auto tags = port_.tags(path)) s = merge::shot_from_tags(path, *tags);
    }
    cache_[path] = s;
    return s;
  }

 private:
  const run_port& port_;
  std::map<std::string, std::optional<merge::shot>> cache_;
};

// Why a run stopped (runner.cpp's words for the same statuses).
std::string why(status s) {
  switch (s) {
    case status::cancelled: return "Stopped. Nothing was written.";
    case status::io: return "The new file could not be written. Check the folder has room and can be written to.";
    case status::out_of_memory: return "There was not enough memory to finish.";
    case status::permission_denied:
      return "MediaViewer may not add photos to your Photos library. Allow it in System Settings, "
             "Privacy & Security, Photos.";
    default: return "Enhance stopped before it finished. Nothing was written.";
  }
}

// The person's marks as the merge reads them: stills only, and a JPEG whose
// RAW lies beside it (a paired stop is marked by its JPEG) with that RAW.
std::vector<std::string> with_raw_twins(const std::vector<std::string>& marked) {
  const auto stem = [](const std::string& p) {
    const std::size_t dot = p.rfind('.');
    return lower(dot == std::string::npos ? p : p.substr(0, dot));
  };
  std::vector<std::string> out;
  std::map<std::string, std::map<std::string, std::string>> raws;  // folder -> stem -> RAW
  for (const std::string& p : marked) {
    if (p.rfind("photos:", 0) == 0) {
      out.push_back(p);
      continue;
    }
    const std::size_t slash = p.find_last_of("/\\");
    if (!still_name(slash == std::string::npos ? p : p.substr(slash + 1))) continue;
    out.push_back(p);
    if (merge::is_raw_name(p)) continue;
    const std::string dir = slash == std::string::npos ? std::string() : p.substr(0, slash);
    auto it = raws.find(dir);
    if (it == raws.end()) {
      it = raws.emplace(dir, std::map<std::string, std::string>{}).first;
      for (const std::string& f : folder_stills(p)) {
        if (merge::is_raw_name(f)) it->second.emplace(stem(f), f);
      }
    }
    if (const auto twin = it->second.find(stem(p)); twin != it->second.end()) out.push_back(twin->second);
  }
  return out;  // one_per_shot keeps the RAW of each pair
}

merge::frame small_frame(const run_port& port, const std::string& path) {
  merge::frame f;
  if (auto pic = port.small(path, 512)) {
    f.width = pic->width;
    f.height = pic->height;
    f.srgb = std::move(pic->rgb);
  }
  return f;
}

// What the pictures of a marked set say, where the tags may mislead (a
// panorama in automatic exposure steps like a bracket; many cameras write no
// focus distance): neighbours that overlap but move are a panorama, the same
// view is a bracket when its exposures differ, else a focus stack. nullopt
// when no pair could be matched.
std::optional<merge::kind> seen_kind(const run_port& port, std::span<const merge::shot> shots) {
  if (!port.small || shots.size() < 2) return std::nullopt;
  std::size_t moved = 0, same = 0;
  merge::frame last = small_frame(port, shots[0].path);
  for (std::size_t i = 1; i < std::min<std::size_t>(shots.size(), 5); ++i) {
    merge::frame next = small_frame(port, shots[i].path);
    const merge::pair_overlap p = merge::measure_overlap(last, next);
    if (p.matched) ++(merge::overlap_ok(p) ? moved : same);
    last = std::move(next);
  }
  if (moved + same == 0) return std::nullopt;
  if (moved > same) return merge::kind::panorama;
  const merge::kind by_tags = merge::guess_kind(shots);
  return by_tags == merge::kind::hdr ? by_tags : merge::kind::focus;
}

// How many neighbours each way the search reads at most.
constexpr std::size_t kLookAround = 80;

}  // namespace

std::optional<merge_found> job_runner::find_merge(const std::string& path, const std::vector<std::string>& marked) {
  if (!merge::available() || !port_.tags || !port_.open_frame || !port_.write_merged) return std::nullopt;
  tag_reader tags(port_);
  // The person's marks: their set, the kind guessed from its tags.
  if (marked.size() >= merge::kMinFrames) {
    std::vector<std::string> paths = merge::one_per_shot(with_raw_twins(marked));
    if (paths.size() < merge::kMinFrames) return std::nullopt;
    std::vector<merge::shot> shots;
    for (const std::string& p : paths) {
      if (shots.size() >= 300) break;  // the card says how many it takes
      std::optional<merge::shot> s = tags.shot_of(p);
      if (!s) {
        s.emplace();
        s->path = p;
      }
      shots.push_back(std::move(*s));
    }
    merge::sort_by_time(shots);
    merge_found f;
    f.marked = true;
    f.k = seen_kind(port_, shots).value_or(merge::guess_kind(shots));
    if (!merge::built(f.k)) f.k = merge::kind::hdr;
    for (const merge::shot& s : shots) f.paths.push_back(s.path);
    if (paths.size() > shots.size()) f.paths.insert(f.paths.end(), paths.begin() + shots.size(), paths.end());
    f.what = merge::describe(f.k, shots, true);
    f.width = shots.front().width;
    f.height = shots.front().height;
    return f;
  }
  // Nothing marked: a group around the photo on screen, from its folder.
  if (path.rfind("photos:", 0) == 0) return std::nullopt;  // the library has no folder to look in
  const std::vector<std::string> all = folder_stills(path);
  const auto at = std::lower_bound(all.begin(), all.end(), path);
  if (at == all.end() || *at != path) return std::nullopt;
  const std::optional<merge::shot> self = tags.shot_of(path);
  if (!self || self->taken_ms == 0) return std::nullopt;
  // Outward from the photo while the neighbours are within a panorama's gap
  // of the run so far and shot with the same camera and lens.
  std::vector<merge::shot> shots{*self};
  const auto idx = static_cast<std::size_t>(at - all.begin());
  for (const int dir : {-1, 1}) {
    std::int64_t edge = self->taken_ms;
    for (std::size_t step = 1; step <= kLookAround; ++step) {
      const std::ptrdiff_t j = static_cast<std::ptrdiff_t>(idx) + dir * static_cast<std::ptrdiff_t>(step);
      if (j < 0 || j >= static_cast<std::ptrdiff_t>(all.size())) break;
      const std::optional<merge::shot> s = tags.shot_of(all[static_cast<std::size_t>(j)]);
      if (!s || s->taken_ms == 0) continue;  // a screenshot, a picture without a date: passed over
      if (std::llabs(s->taken_ms - edge) > merge::kPanoGapMs || !merge::same_setup(*self, *s)) break;
      edge = s->taken_ms;
      shots.push_back(*s);
    }
  }
  // RAW + JPEG pairs: the RAW.
  {
    std::vector<std::string> paths;
    for (const merge::shot& s : shots) paths.push_back(s.path);
    const std::vector<std::string> keep = merge::one_per_shot(paths);
    const std::set<std::string> kept(keep.begin(), keep.end());
    std::string self_path = path;
    if (!kept.count(path)) {
      // The photo on screen is the JPEG of a pair: its RAW stands for it.
      const auto stem = [](const std::string& p) {
        const std::size_t dot = p.rfind('.');
        return dot == std::string::npos ? p : p.substr(0, dot);
      };
      for (const std::string& k : keep) {
        if (stem(k) == stem(path)) self_path = k;
      }
    }
    std::erase_if(shots, [&](const merge::shot& s) { return !kept.count(s.path); });
    merge::sort_by_time(shots);
    if (shots.size() < merge::kMinFrames) return std::nullopt;
    const auto me = std::find_if(shots.begin(), shots.end(), [&](const merge::shot& s) { return s.path == self_path; });
    if (me == shots.end()) return std::nullopt;
    const auto mine = static_cast<std::size_t>(me - shots.begin());
    const std::vector<merge::group> groups = merge::exposure_and_focus_groups(shots);
    std::optional<merge::group> g = merge::group_of(groups, mine);
    if (!g) {
      // A panorama: a run the pictures confirm, each neighbour overlapping.
      const std::vector<merge::group> runs = merge::panorama_runs(shots, groups);
      const std::optional<merge::group> run = merge::group_of(runs, mine);
      if (!run || !port_.small) return std::nullopt;
      std::vector<merge::frame> small(run->count);
      for (std::size_t i = 0; i < run->count; ++i) small[i] = small_frame(port_, shots[run->first + i].path);
      const std::size_t pairs = run->count - 1;
      const std::unique_ptr<bool[]> ok(new bool[pairs]());
      for (std::size_t i = 0; i < pairs; ++i) ok[i] = merge::overlap_ok(merge::measure_overlap(small[i], small[i + 1]));
      const std::vector<merge::group> pieces = merge::split_run(*run, std::span<const bool>(ok.get(), pairs));
      g = merge::group_of(pieces, mine);
      if (!g) return std::nullopt;
    }
    if (!merge::built(g->k)) return std::nullopt;
    merge_found f;
    f.k = g->k;
    const std::span<const merge::shot> members(shots.data() + g->first, g->count);
    for (const merge::shot& s : members) f.paths.push_back(s.path);
    f.what = merge::describe(f.k, members, false);
    f.width = members.front().width;
    f.height = members.front().height;
    return f;
  }
}

void job_runner::run_merge(job_request r, job_events ev) {
  const auto fail = [&](const std::string& message) {
    if (ev.done) ev.done(false, "", message);
  };
  const job_request::merge_part& m = *r.merge;
  if (!merge::available()) return fail("This version of Enhance cannot merge photos.");
  if (m.paths.size() < merge::kMinFrames) return fail("Mark two or more photos to merge.");
  if (ev.progress) ev.progress(0);
  // HDR from RAW files reads each one's linear develop, unbrightened, so the
  // exposures stay apart; anything else, the picture as shot.
  const bool linear = m.k == merge::kind::hdr &&
                      std::all_of(m.paths.begin(), m.paths.end(), [](const std::string& p) { return merge::is_raw_name(p); });
  tag_reader tags(port_);
  std::vector<merge::frame> frames;
  frames.reserve(m.paths.size());
  const double read_share = linear ? 0.3 : 0.15;
  for (std::size_t i = 0; i < m.paths.size(); ++i) {
    if (cancel_.load()) return fail(why(status::cancelled));
    auto f = port_.open_frame(m.paths[i], linear);
    if (!f) {
      if (f.error() == status::out_of_memory) return fail(why(status::out_of_memory));
      return fail("Enhance cannot read one of these photos.");
    }
    if (std::optional<merge::shot> s = tags.shot_of(m.paths[i])) f->facts = std::move(*s);
    f->facts.path = m.paths[i];
    frames.push_back(std::move(*f));
    if (ev.progress) ev.progress(read_share * static_cast<double>(i + 1) / static_cast<double>(m.paths.size()));
  }
  const auto progress = [&](double f) {
    if (cancel_.load()) return false;
    if (ev.progress) ev.progress(read_share + (0.97 - read_share) * std::clamp(f, 0.0, 1.0));
    return true;
  };
  const int threads = std::max(1, static_cast<int>(r.policy.threads));
  merge::merged out;
  switch (m.k) {
    case merge::kind::hdr: {
      merge::hdr_options o;
      o.look = m.look;
      o.deghost = m.deghost;
      out = merge::merge_hdr(frames, o, progress, threads);
      break;
    }
    case merge::kind::panorama: {
      merge::pano_options o;
      o.keep_canvas = m.keep_canvas;
      o.max_pixels = kMaxStillPixels;
      o.max_edge = kMaxStillEdge;
      out = merge::stitch(frames, o, progress, threads);
      break;
    }
    case merge::kind::focus: out = merge::stack_focus(frames, progress, threads); break;
  }
  frames.clear();
  frames.shrink_to_fit();
  if (cancel_.load()) return fail(why(status::cancelled));
  if (!out.ok()) return fail(out.error.empty() ? why(status::cancelled) : out.error);
  // The reference frame first: its metadata is the new photo's, and the new
  // file goes beside it. Frames a panorama left out are not its sources.
  std::vector<std::string> sources;
  const std::size_t ref = out.reference < m.paths.size() ? out.reference : 0;
  sources.push_back(m.paths[ref]);
  for (std::size_t i = 0; i < m.paths.size(); ++i) {
    if (i == ref || std::find(out.left_out.begin(), out.left_out.end(), i) != out.left_out.end()) continue;
    sources.push_back(m.paths[i]);
  }
  if (sources.size() < merge::kMinFrames) return fail("These photos did not overlap enough to merge.");
  auto written = port_.write_merged(out, sources, suffix_of(m.k), merge::kind_name(m.k));
  if (!written) return fail(why(written.error()));
  if (ev.progress) ev.progress(1);
  // The whole path: the new file is beside the reference, which need not be
  // the photo on screen.
  if (ev.done) ev.done(true, *written, out.note);
}

}  // namespace mv::enhance
