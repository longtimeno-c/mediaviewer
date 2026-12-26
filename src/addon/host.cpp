// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addon/host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <optional>
#include <string_view>
#include <span>
#include <thread>
#include <vector>

#include "core/keep_ranges.h"
#include "addon/catalogue_port.h"
#include "addon/settings_values.h"
#include "io/content_hash.h"
#include "io/file_port.h"
#include "io/pairing.h"
#include "io/replace.h"
#include "io/verified_copy.h"

namespace mv::addon {
namespace {

host_table& self(void* host) { return *static_cast<host_table*>(host); }

mv_status to_mv(status s) noexcept { return static_cast<mv_status>(s); }

template <typename Fn>
mv_status guarded(Fn&& fn) noexcept {
  try {
    return fn();
  } catch (...) {
    return MV_ERR_INTERNAL;
  }
}

mv_status copy_out(const std::string& text, char* out, uint32_t cap) {
  if (!out || cap == 0 || text.size() + 1 > cap) return MV_ERR_INVALID_ARG;
  std::memcpy(out, text.c_str(), text.size() + 1);
  return MV_OK;
}

template <std::size_t N>
void fill(char (&dst)[N], const std::string& src) {
  const std::size_t n = std::min(src.size(), N - 1);
  std::memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

void to_volume(const io::volume_info& v, mv_addon_volume& out) {
  out = mv_addon_volume{};
  fill(out.volume_id, v.volume_id);
  fill(out.root_utf8, v.root_utf8);
  fill(out.label_utf8, v.label_utf8);
  fill(out.device_key, v.device_key);
  out.total_bytes = v.total_bytes;
  out.free_bytes = v.free_bytes;
  out.removable = v.removable ? 1u : 0u;
  out.network = v.network ? 1u : 0u;
  out.read_only = v.read_only ? 1u : 0u;
}

// ---- the table's thunks ------------------------------------------------------

mv_status MV_CALL t_walk(void*, const char* root, int32_t depth, mv_addon_walk_fn visit, void* user) {
  return guarded([&] {
    if (!root || !visit) return MV_ERR_INVALID_ARG;
    auto r = io::walk_files(root, depth, [&](const io::tree_entry& e) {
      // Table v1's promise: every file listed is on this machine. A copy
      // from it must never start a download.
      if (e.cloud_only) return true;
      mv_addon_file_entry fe{e.path_utf8.c_str(), e.relative_utf8.c_str(), e.name_utf8.c_str(),
                             e.size, e.mtime_unix};
      return visit(user, &fe) != 0;
    });
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_walk2(void*, const char* root, int32_t depth, mv_addon_walk2_fn visit, void* user) {
  return guarded([&] {
    if (!root || !visit) return MV_ERR_INVALID_ARG;
    bool incomplete = false;
    auto r = io::walk_files(root, depth, [&](const io::tree_entry& e) {
      mv_addon_file_entry2 fe{sizeof(mv_addon_file_entry2), e.cloud_only ? MV_ADDON_FILE_CLOUD_ONLY : 0u,
                              e.path_utf8.c_str(), e.relative_utf8.c_str(), e.name_utf8.c_str(),
                              e.size, e.mtime_unix};
      return visit(user, &fe) != 0;
    }, &incomplete);
    if (!r) return to_mv(r.error());
    return incomplete ? MV_ERR_IO : MV_OK;  // what could be listed has been
  });
}

mv_status MV_CALL t_stat(void*, const char* path, uint64_t* size, int64_t* mtime, uint32_t* is_dir) {
  return guarded([&] {
    if (!path) return MV_ERR_INVALID_ARG;
    auto st = io::stat_path(path);
    if (!st) return to_mv(st.error());
    if (size) *size = st->size;
    if (mtime) *mtime = st->mtime_unix;
    if (is_dir) *is_dir = st->is_directory ? 1u : 0u;
    return MV_OK;
  });
}

mv_status MV_CALL t_mkdirs(void*, const char* dir) {
  return guarded([&] {
    if (!dir) return MV_ERR_INVALID_ARG;
    auto r = io::make_directories(dir);
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_remove(void*, const char* path) {
  return guarded([&] {
    if (!path) return MV_ERR_INVALID_ARG;
    auto r = io::remove_file(path);
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_hash(void*, const char* path, uint32_t uncached,
                         int32_t(MV_CALL* is_cancelled)(void*), void(MV_CALL* yield)(void*),
                         void* user, uint8_t out[32]) {
  return guarded([&] {
    if (!path || !out) return MV_ERR_INVALID_ARG;
    std::atomic<bool> cancel{false};
    const std::function<void()> y = [&] {
      if (yield) yield(user);
      if (is_cancelled && is_cancelled(user)) cancel = true;
    };
    auto h = io::hash_file(path, uncached ? io::read_mode::uncached : io::read_mode::sequential,
                           &cancel, y);
    if (!h) return to_mv(h.error());
    std::memcpy(out, h->bytes.data(), 32);
    return MV_OK;
  });
}

mv_status MV_CALL t_copy(void* host, const mv_addon_copy_request* req, mv_addon_copy_result* out) {
  return guarded([&] {
    if (!req || !out || !req->source_utf8 || !req->targets_utf8 || req->target_count == 0 ||
        req->target_count > MV_ADDON_COPY_MAX_TARGETS) {
      return MV_ERR_INVALID_ARG;
    }
    std::vector<std::string> targets;
    for (uint32_t i = 0; i < req->target_count; ++i) {
      if (!req->targets_utf8[i]) return MV_ERR_INVALID_ARG;
      targets.emplace_back(req->targets_utf8[i]);
    }
    std::atomic<bool> cancel{false};
    io::copy_options o;
    // Deep writes to a share, deep reads only from one: a card is still read
    // one request at a time (docs/design/18 "Throughput"; docs/design/12 2026-10-01).
    io::copy_profile_for(req->source_utf8, targets.front()).apply(o);
    o.read_back = req->read_back != 0;
    o.retries = static_cast<int>(std::min<uint32_t>(req->retries, 3));
    o.cancel = &cancel;
    o.yield = [&] {
      if (req->yield) req->yield(req->user);
      if (req->is_cancelled && req->is_cancelled(req->user)) cancel = true;
    };
    if (req->on_progress) {
      o.on_progress = [&](std::uint64_t d) { req->on_progress(req->user, d); };
    }
    io::copy_fault fault;
    if (self(host).services().test_hooks && req->fault_times > 0) {
      fault.target = req->fault_target;
      fault.offset = req->fault_offset;
      fault.times = static_cast<int>(req->fault_times);
      o.fault = &fault;
    }
    auto r = io::verified_copy(req->source_utf8, targets, o);
    *out = mv_addon_copy_result{};
    out->target_count = req->target_count;
    if (!r) {
      for (uint32_t i = 0; i < req->target_count; ++i) {
        out->outcome[i] = r.error() == status::cancelled ? MV_COPY_CANCELLED : MV_COPY_WRITE_FAILED;
      }
      return to_mv(r.error());
    }
    std::memcpy(out->source_hash, r->source_hash.bytes.data(), 32);
    out->bytes = r->bytes;
    out->source_unstable = r->source_unstable ? 1u : 0u;
    for (uint32_t i = 0; i < req->target_count; ++i) {
      out->outcome[i] = static_cast<uint32_t>(r->targets[i].outcome);
      out->retried[i] = r->targets[i].retried ? 1u : 0u;
    }
    return MV_OK;
  });
}

mv_status MV_CALL t_write_new(void*, const char* path, const void* bytes, uint64_t length) {
  return guarded([&] {
    if (!path || (!bytes && length)) return MV_ERR_INVALID_ARG;
    auto r = io::write_new(path, std::span<const std::uint8_t>(
                                     static_cast<const std::uint8_t*>(bytes),
                                     static_cast<std::size_t>(length)));
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_volume_of(void*, const char* path, mv_addon_volume* out) {
  return guarded([&] {
    if (!path || !out) return MV_ERR_INVALID_ARG;
    auto v = io::volume_of(path);
    if (!v) return to_mv(v.error());
    to_volume(*v, *out);
    return MV_OK;
  });
}

mv_status MV_CALL t_list_volumes(void*, mv_addon_volume* out, uint32_t cap, uint32_t* count) {
  return guarded([&] {
    if (!out && cap) return MV_ERR_INVALID_ARG;
    auto v = io::list_volumes();
    if (!v) return to_mv(v.error());
    const auto n = static_cast<uint32_t>(std::min<std::size_t>(v->size(), cap));
    for (uint32_t i = 0; i < n; ++i) to_volume((*v)[i], out[i]);
    if (count) *count = n;
    return MV_OK;
  });
}

mv_status MV_CALL t_eject(void*, const char* root) {
  return guarded([&] {
    if (!root) return MV_ERR_INVALID_ARG;
    auto r = io::eject_volume(root);
    return r ? MV_OK : to_mv(r.error());
  });
}

void on_io_volume(void* user, io::volume_event event, const char* root) {
  auto& w = *static_cast<host_table::watch_state*>(user);
  void(MV_CALL* cb)(void*, std::uint32_t, const char*) = nullptr;
  void* cb_user = nullptr;
  {
    std::lock_guard lock(w.m);
    cb = w.cb;
    cb_user = w.user;
  }
  if (cb) cb(cb_user, static_cast<std::uint32_t>(event), root);
}

mv_status MV_CALL t_watch(void* host, void(MV_CALL* cb)(void*, std::uint32_t, const char*),
                          void* user) {
  return guarded([&] {
    auto& w = self(host).watch;
    if (!cb) {
      self(host).stop_watch();
      return MV_OK;
    }
    // `control` serialises start / stop; `m` only guards the callback, so
    // the watcher thread never waits on a start or stop in progress.
    std::lock_guard control(w.control);
    {
      std::lock_guard lock(w.m);
      w.cb = cb;
      w.user = user;
    }
    if (!w.running) {
      if (!w.watcher.start(&on_io_volume, &w)) return MV_ERR_IO;
      w.running = true;
    }
    return MV_OK;
  });
}

void on_io_tree(void* user, std::uint32_t root, std::string_view dir, std::uint32_t flags) {
  auto& t = *static_cast<host_table::tree_state*>(user);
  void(MV_CALL* cb)(void*, std::uint32_t, const char*, std::uint32_t) = nullptr;
  void* cb_user = nullptr;
  {
    std::lock_guard lock(t.m);
    cb = t.cb;
    cb_user = t.user;
  }
  if (!cb) return;
  const std::string z(dir);
  cb(cb_user, root, z.c_str(), flags);
}

mv_status MV_CALL t_watch_tree(void* host, const char* const* roots, uint32_t count,
                               void(MV_CALL* cb)(void*, uint32_t, const char*, uint32_t), void* user,
                               uint8_t* out_ok) {
  return guarded([&] {
    if (out_ok) std::fill(out_ok, out_ok + count, std::uint8_t{0});
    if (count == 0 || !cb) {
      self(host).stop_trees();
      return MV_OK;
    }
    if (!roots) return MV_ERR_INVALID_ARG;
    std::vector<std::string> list;
    list.reserve(count);
    for (uint32_t i = 0; i < count; ++i) list.emplace_back(roots[i] ? roots[i] : "");
    auto& t = self(host).trees;
    std::lock_guard control(t.control);
    {
      std::lock_guard lock(t.m);
      t.cb = cb;
      t.user = user;
    }
    std::vector<bool> ok;
    const auto started = t.watcher.start(list, &on_io_tree, &t, ok);
    if (out_ok) {
      for (uint32_t i = 0; i < count && i < ok.size(); ++i) out_ok[i] = ok[i] ? 1 : 0;
    }
    return started ? MV_OK : to_mv(started.error());
  });
}

mv_status MV_CALL t_capture(void* host, const char* path, mv_addon_capture* out) {
  return guarded([&] {
    if (!path || !out) return MV_ERR_INVALID_ARG;
    *out = mv_addon_capture{};
    const auto& capture = self(host).services().capture;
    if (!capture) return MV_ERR_UNSUPPORTED_FORMAT;
    return capture(path, *out) ? MV_OK : MV_ERR_UNSUPPORTED_FORMAT;
  });
}

mv_status MV_CALL t_tag_facts(void* host, const char* path, mv_addon_tag_facts* out) {
  return guarded([&] {
    // An add-on built before #405 passes the shorter struct: it gets what it
    // knows, and struct_size says how much was written.
    if (!path || !out || out->struct_size < MV_ADDON_TAG_FACTS_V1_SIZE) return MV_ERR_INVALID_ARG;
    const std::uint32_t size = std::min<std::uint32_t>(out->struct_size, sizeof(mv_addon_tag_facts));
    mv_addon_tag_facts full{};
    full.struct_size = sizeof(mv_addon_tag_facts);
    const auto& facts = self(host).services().tag_facts;
    if (!facts) return MV_ERR_UNSUPPORTED_FORMAT;
    const bool ok = facts(path, full);
    full.struct_size = size;
    std::memcpy(out, &full, size);
    return ok ? MV_OK : MV_ERR_IO;
  });
}

mv_status MV_CALL t_read_cues(void* host, const char* path, int64_t start_ms, int64_t max_ms, uint32_t max_cues,
                              mv_addon_cue_fn visit, void* user) {
  return guarded([&] {
    if (!path || !visit) return MV_ERR_INVALID_ARG;
    const auto& read = self(host).services().read_cues;
    if (!read) return MV_ERR_UNSUPPORTED_FORMAT;
    const expected r = read(path, start_ms, max_ms, max_cues, [&](const host_services::cue& c) {
      mv_addon_cue out{};
      out.struct_size = sizeof(out);
      out.kind = c.kind;
      out.start_ms = c.start_ms;
      out.end_ms = c.end_ms;
      out.text_utf8 = c.text.c_str();
      return visit(user, &out) != 0;
    });
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_document_text(void* host, const char* path, mv_addon_doc_text_fn visit, void* user) {
  return guarded([&] {
    if (!path || !visit) return MV_ERR_INVALID_ARG;
    const auto& read = self(host).services().document_text;
    if (!read) return MV_ERR_UNSUPPORTED_FORMAT;
    const expected r = read(path, [&](const document_line& l) {
      mv_addon_doc_text out{};
      out.struct_size = sizeof(out);
      out.page = l.page;
      out.page_count = l.page_count;
      out.text_utf8 = l.text.c_str();
      return visit(user, &out) != 0;
    });
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_pair(void*, const char* const* names, uint32_t count, uint32_t* partner,
                         uint32_t* kind) {
  return guarded([&] {
    if ((!names || !partner || !kind) && count) return MV_ERR_INVALID_ARG;
    // The viewer's own pairing (io/pairing.h). The index rides in path_utf8
    // so the result maps back to the caller's positions.
    std::vector<io::dir_entry> entries(count);
    for (uint32_t i = 0; i < count; ++i) {
      if (!names[i]) return MV_ERR_INVALID_ARG;
      entries[i].name_utf8 = names[i];
      entries[i].path_utf8 = std::to_string(i);
      partner[i] = UINT32_MAX;
      kind[i] = 0;
    }
    for (const io::listed_item& item : io::pair_listing(std::move(entries))) {
      if (item.kind == io::pair_kind::none) continue;
      const auto a = static_cast<uint32_t>(std::stoul(item.primary.path_utf8));
      const auto b = static_cast<uint32_t>(std::stoul(item.secondary.path_utf8));
      partner[a] = b;
      partner[b] = a;
      kind[a] = kind[b] = static_cast<uint32_t>(item.kind);
    }
    return MV_OK;
  });
}

mv_status MV_CALL t_thumbnail(void* host, const char* path, char* out, uint32_t cap) {
  return guarded([&] {
    if (!path) return MV_ERR_INVALID_ARG;
    const auto& thumb = self(host).services().thumbnail;
    if (!thumb) return MV_ERR_UNSUPPORTED_FORMAT;
    auto r = thumb(path);
    return r ? copy_out(*r, out, cap) : to_mv(r.error());
  });
}

int32_t MV_CALL t_should_yield(void* host) {
  try {
    const auto& fn = self(host).services().should_yield;
    return fn && fn() ? 1 : 0;
  } catch (...) {
    return 0;
  }
}

void MV_CALL t_post(void* host, const mv_addon_event* e) {
  try {
    const auto& fn = self(host).services().post;
    if (fn && e) fn(*e);
  } catch (...) {
  }
}

uint64_t MV_CALL t_corr(void*) {
  static std::atomic<uint64_t> next{1ull << 48};  // apart from the ABI's own ids
  return next.fetch_add(1);
}

mv_status MV_CALL t_data_dir(void* host, char* out, uint32_t cap) {
  return guarded([&] {
    const std::string& dir = self(host).services().data_dir;
    if (dir.empty()) return MV_ERR_IO;
    if (auto made = io::make_directories(dir); !made) return to_mv(made.error());
    return copy_out(dir, out, cap);
  });
}

mv_status MV_CALL t_library(void* host, char* out, uint32_t cap) {
  return guarded([&] {
    const std::string& dir = self(host).services().default_library;
    if (dir.empty()) return MV_ERR_IO;
    return copy_out(dir, out, cap);
  });
}

// ---- v2: pixels -----------------------------------------------------------

// Copies an image into the caller's buffer; a short buffer reports its size.
mv_status give_rgb(const rgb_image& img, uint8_t* out, uint64_t cap, uint32_t* w, uint32_t* h) {
  if (w) *w = img.width;
  if (h) *h = img.height;
  if (!out || cap < img.rgb.size()) return MV_ERR_INVALID_ARG;
  std::memcpy(out, img.rgb.data(), img.rgb.size());
  return MV_OK;
}

mv_status MV_CALL t_still_rgb(void* host, const char* path, uint32_t max_edge, uint8_t* out,
                              uint64_t cap, uint32_t* w, uint32_t* h) {
  return guarded([&] {
    if (!path || max_edge == 0) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().still_rgb;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto img = fn(path, max_edge);
    return img ? give_rgb(*img, out, cap, w, h) : to_mv(img.error());
  });
}

// A sampler handed across the table: the host's object plus the one frame
// that did not fit the caller's buffer, kept until it asks again.
struct sampler_box {
  std::unique_ptr<video_sampler> s;
  bool pending = false;
  sampled_frame held;
};

mv_status MV_CALL t_sampler_open(void* host, const char* path, const mv_addon_sampler_options* o,
                                 mv_addon_video_info* info, void** out) {
  return guarded([&] {
    if (!path || !out) return MV_ERR_INVALID_ARG;
    *out = nullptr;
    const auto& fn = self(host).services().open_sampler;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    sampler_options opts;
    if (o && o->struct_size >= sizeof(mv_addon_sampler_options)) {
      opts.min_gap_ms = o->min_gap_ms;
      opts.max_gap_ms = o->max_gap_ms;
      opts.max_long_edge = o->max_long_edge ? o->max_long_edge : 512;
      opts.start_ms = o->start_ms;
    }
    auto s = fn(path, opts);
    if (!s) return to_mv(s.error());
    if (info) {
      const video_facts& f = (*s)->facts();
      *info = mv_addon_video_info{};
      info->duration_ms = f.duration_ms;
      info->width = f.width;
      info->height = f.height;
      info->hdr = f.hdr ? 1u : 0u;
    }
    auto box = std::make_unique<sampler_box>();
    box->s = std::move(*s);
    *out = box.release();
    return MV_OK;
  });
}

mv_status MV_CALL t_sampler_next(void*, void* sampler, uint8_t* out, uint64_t cap,
                                 mv_addon_sampled_frame* frame) {
  return guarded([&] {
    if (!sampler || !frame) return MV_ERR_INVALID_ARG;
    auto& box = *static_cast<sampler_box*>(sampler);
    if (!box.pending) {
      auto f = box.s->next();
      if (!f) return to_mv(f.error());
      box.held = std::move(*f);
      box.pending = true;
    }
    const sampled_frame& f = box.held;
    *frame = mv_addon_sampled_frame{};
    frame->width = f.image.width;
    frame->height = f.image.height;
    frame->pts_ms = f.pts_ms;
    frame->pts_tb = f.pts_tb;
    frame->tb_num = f.tb_num;
    frame->tb_den = f.tb_den;
    frame->flags = f.end ? MV_ADDON_FRAME_END
                         : (f.keyframe ? MV_ADDON_FRAME_KEYFRAME : MV_ADDON_FRAME_GRID_FILL);
    if (f.end) {
      box.pending = false;
      return MV_OK;
    }
    if (!out || cap < f.image.rgb.size()) return MV_ERR_INVALID_ARG;  // kept for the retry
    std::memcpy(out, f.image.rgb.data(), f.image.rgb.size());
    box.pending = false;
    return MV_OK;
  });
}

void MV_CALL t_sampler_close(void*, void* sampler) {
  try {
    delete static_cast<sampler_box*>(sampler);
  } catch (...) {
  }
}

mv_status MV_CALL t_video_frame(void* host, const char* path, int64_t pts_ms, uint32_t max_edge,
                                uint8_t* out, uint64_t cap, uint32_t* w, uint32_t* h) {
  return guarded([&] {
    if (!path || max_edge == 0) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().video_frame;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto img = fn(path, pts_ms, max_edge);
    return img ? give_rgb(*img, out, cap, w, h) : to_mv(img.error());
  });
}

mv_status MV_CALL t_moment_thumb(void* host, const char* path, int64_t pts_ms, const uint8_t* rgb,
                                 uint32_t width, uint32_t height, char* out, uint32_t cap) {
  return guarded([&] {
    if (!path) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().moment_thumbnail;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    rgb_image img;
    if (rgb) {
      if (width == 0 || height == 0 || width > 16384 || height > 16384) return MV_ERR_INVALID_ARG;
      img.width = width;
      img.height = height;
      img.rgb.assign(rgb, rgb + static_cast<std::size_t>(width) * height * 3);
    }
    auto r = fn(path, pts_ms, rgb ? &img : nullptr);
    return r ? copy_out(*r, out, cap) : to_mv(r.error());
  });
}

mv_status MV_CALL t_piece_dir(void* host, const char* piece, char* out, uint32_t cap) {
  return guarded([&] {
    if (!piece) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().piece_dir;
    if (!fn) return MV_ERR_IO;
    auto r = fn(piece);
    return r ? copy_out(*r, out, cap) : to_mv(r.error());
  });
}

struct audio_box {
  std::unique_ptr<audio_stream> s;
};

mv_status MV_CALL t_audio_open(void* host, const char* path, uint32_t rate, int64_t start_ms,
                               int64_t* duration_ms, void** out) {
  return guarded([&] {
    if (!path || !out || rate < 8000 || rate > 96000) return MV_ERR_INVALID_ARG;
    *out = nullptr;
    const auto& fn = self(host).services().open_audio;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto s = fn(path, rate, start_ms);
    if (!s) return to_mv(s.error());
    if (duration_ms) *duration_ms = (*s)->duration_ms();
    auto box = std::make_unique<audio_box>();
    box->s = std::move(*s);
    *out = box.release();
    return MV_OK;
  });
}

mv_status MV_CALL t_audio_read(void*, void* audio, float* out, uint32_t max_samples, uint32_t* count,
                               int64_t* start_ms) {
  return guarded([&] {
    if (!audio || !out || !count || max_samples == 0) return MV_ERR_INVALID_ARG;
    std::int64_t t = 0;
    auto r = static_cast<audio_box*>(audio)->s->read(max_samples, t);
    if (!r) return to_mv(r.error());
    std::memcpy(out, r->data(), r->size() * sizeof(float));
    *count = static_cast<uint32_t>(r->size());
    if (start_ms) *start_ms = t;
    return MV_OK;
  });
}

void MV_CALL t_audio_close(void*, void* audio) {
  try {
    delete static_cast<audio_box*>(audio);
  } catch (...) {
  }
}

mv_status MV_CALL t_thumbnail_jpeg(void* host, const char* path, int64_t pts_ms, uint8_t* out,
                                   uint64_t cap, uint64_t* out_size) {
  return guarded([&] {
    if (!path || !out_size) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().thumbnail_jpeg;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto r = fn(path, pts_ms);
    if (!r) return to_mv(r.error());
    *out_size = r->size();
    if (!out || cap < r->size()) return MV_ERR_INVALID_ARG;
    std::memcpy(out, r->data(), r->size());
    return MV_OK;
  });
}

mv_status MV_CALL t_thumbnail_store_jpeg(void* host, const char* path, int64_t pts_ms, const uint8_t* jpeg,
                                         uint64_t size) {
  return guarded([&] {
    if (!path || !jpeg || size == 0) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().store_thumbnail_jpeg;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto r = fn(path, pts_ms, std::span<const std::uint8_t>(jpeg, static_cast<std::size_t>(size)));
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_recycle(void* host, const char* path, uint32_t* out_refused) {
  return guarded([&] {
    if (!path || !out_refused) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().recycle;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto r = fn(path);
    if (!r) return to_mv(r.error());
    *out_refused = *r ? 0u : 1u;
    return MV_OK;
  });
}

mv_status MV_CALL t_settings_get(void* host, const char* key, char* out, uint32_t cap,
                                 uint32_t* out_size) {
  return guarded([&] {
    if (!key || !out_size) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().setting;
    if (!fn) return MV_ERR_IO;
    auto r = fn(key);
    if (!r) return r.error() == status::invalid_arg ? MV_ERR_IO : to_mv(r.error());
    *out_size = static_cast<uint32_t>(r->size() + 1);
    if (!out || cap < r->size() + 1) return MV_ERR_INVALID_ARG;
    std::memcpy(out, r->c_str(), r->size() + 1);
    return MV_OK;
  });
}

mv_status MV_CALL t_trash_item(void* host, const char* key, uint32_t* out_refused, char* out, uint32_t cap,
                               uint32_t* out_size) {
  return guarded([&] {
    if (!key || !*key || !out_refused || !out_size) return MV_ERR_INVALID_ARG;
    if (std::string_view(key).starts_with("photos:")) return MV_ERR_UNSUPPORTED_FORMAT;
    const auto& fn = self(host).services().trash_item;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto r = fn(key);
    if (!r) return to_mv(r.error());
    *out_refused = r->refused ? 1u : 0u;
    *out_size = static_cast<uint32_t>(r->at.size() + 1);
    if (!out || cap < r->at.size() + 1) return MV_ERR_INVALID_ARG;
    std::memcpy(out, r->at.c_str(), r->at.size() + 1);
    return MV_OK;
  });
}

mv_status MV_CALL t_put_back_item(void* host, const char* key, const char* at, uint32_t* out_taken) {
  return guarded([&] {
    if (!key || !*key || !at || !*at || !out_taken) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().put_back_item;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto r = fn(key, at);
    if (!r) return to_mv(r.error());
    *out_taken = *r ? 0u : 1u;
    return MV_OK;
  });
}

mv_status MV_CALL t_note_deleted_photos(void* host, const char* const* keys, uint32_t count, uint32_t withdraw) {
  return guarded([&] {
    if (!keys && count > 0) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().note_deleted_photos;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    std::vector<std::string> ks;
    for (uint32_t i = 0; i < count; ++i) {
      if (keys[i] && std::string_view(keys[i]).starts_with("photos:")) ks.emplace_back(keys[i]);
    }
    return fn(ks, withdraw != 0) ? MV_OK : MV_ERR_IO;
  });
}

// ---- v3: screens and slots (docs/design/25 PRs 58-59) ------------------------------

std::string str_of(const char* s) { return s ? std::string(s) : std::string(); }

mv_status MV_CALL t_screen_post(void* host, const char* screen, uint64_t g, const char* tree) {
  return guarded([&] {
    if (!screen || !tree) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    return to_mv(t.slots().post_screen(t.addon_id(), screen, g, tree));
  });
}

mv_status MV_CALL t_screen_diff(void* host, const char* screen, uint64_t g, const char* diff) {
  return guarded([&] {
    if (!screen || !diff) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    return to_mv(t.slots().post_diff(t.addon_id(), screen, g, diff));
  });
}

mv_status MV_CALL t_surface_post(void* host, const char* screen, const char* surface, uint64_t g,
                                 const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride) {
  return guarded([&] {
    if (!screen || !surface) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    return to_mv(t.slots().post_surface(t.addon_id(), screen, surface, g, bgra, w, h, stride));
  });
}

mv_status MV_CALL t_search_post(void* host, const char* provider, uint64_t g,
                                const mv_slot_search_row* rows, uint32_t count, uint32_t done) {
  return guarded([&] {
    if (!provider || (count && !rows)) return MV_ERR_INVALID_ARG;
    std::vector<slot_registry::search_row> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      if (!rows[i].path_utf8) continue;
      out.push_back({rows[i].path_utf8, str_of(rows[i].why_utf8)});
    }
    host_table& t = self(host);
    return to_mv(t.slots().post_search(t.addon_id(), provider, g, std::move(out), done != 0));
  });
}

void MV_CALL t_search_progress(void* host, const char* provider, uint64_t g, uint32_t done,
                               uint32_t total) {
  (void)guarded([&] {
    if (!provider) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    t.slots().search_progress(t.addon_id(), provider, g, done, total);
    return MV_OK;
  });
}

int32_t MV_CALL t_is_stale(void* host, uint64_t g) {
  try {
    host_table& t = self(host);
    return t.slots().is_stale(t.addon_id(), g) ? 1 : 0;
  } catch (...) {
    return 1;
  }
}

mv_status MV_CALL t_badges_post(void* host, const char* badge, uint64_t g, const char* const* paths,
                                uint32_t count, uint32_t replace) {
  return guarded([&] {
    if (!badge || (count && !paths)) return MV_ERR_INVALID_ARG;
    std::vector<std::string> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      if (paths[i]) out.emplace_back(paths[i]);
    }
    host_table& t = self(host);
    return to_mv(t.slots().post_badges(t.addon_id(), badge, g, std::move(out), replace != 0));
  });
}

mv_status MV_CALL t_status_post(void* host, const char* item, const char* text) {
  return guarded([&] {
    if (!item) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    return to_mv(t.slots().post_status(t.addon_id(), item, str_of(text)));
  });
}

mv_status MV_CALL t_screen_show(void* host, const char* screen, uint32_t show) {
  return guarded([&] {
    if (!screen) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    return to_mv(t.slots().show_screen(t.addon_id(), screen, show != 0));
  });
}

// #601: a Places folder-map dot asks the viewer to show its file.
mv_status MV_CALL t_open_item(void* host, const char* screen, uint64_t g, const char* path) {
  return guarded([&] {
    if (!screen || !path) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    return to_mv(t.slots().open_item(t.addon_id(), screen, g, path));
  });
}

// 0.38: a window asks the viewer to show files as a list (the Places world map).
mv_status MV_CALL t_open_list(void* host, const char* screen, uint64_t g, const char* title, const char* const* paths,
                              uint32_t count, uint32_t select) {
  return guarded([&] {
    if (!screen || !title || !paths || count == 0 || count > 10000) return MV_ERR_INVALID_ARG;
    std::vector<std::string> list;
    list.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      if (!paths[i]) return MV_ERR_INVALID_ARG;
      list.emplace_back(paths[i]);
    }
    host_table& t = self(host);
    return to_mv(t.slots().open_list(t.addon_id(), screen, g, title, std::move(list), select));
  });
}

mv_status MV_CALL t_location_of(void* host, const char* path, mv_addon_location* out) {
  return guarded([&] {
    if (!path || !out) return MV_ERR_INVALID_ARG;
    *out = mv_addon_location{};
    auto st = io::stat_path(path);
    if (!st || st->is_directory) return MV_ERR_IO;
    *out = cached_location(path, st->size, st->mtime_unix, self(host).services().location);
    return MV_OK;
  });
}

mv_status MV_CALL t_locations_in(void* host, const char* folder, uint64_t g, mv_addon_location_fn visit,
                                 void* user) {
  return guarded([&] {
    if (!folder || !visit) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    mv_status result = MV_OK;
    // Not recursive (depth 0): the folder the person is looking at. Files only
    // a cloud provider holds are skipped: reading them would download them.
    auto walked = io::walk_files(folder, 0, [&](const io::tree_entry& e) {
      if (e.cloud_only) return true;
      // Stale also once the add-on is being removed: detach joins this worker,
      // so the walk must notice and stop rather than finish the folder.
      const auto stale = [&] { return t.slots().is_stale(t.addon_id(), g); };
      if (stale()) {
        result = MV_ERR_CANCELLED;
        return false;
      }
      mv_addon_location_entry entry{};
      entry.path_utf8 = e.path_utf8.c_str();
      // A cache hit costs no read, so it does not wait.
      if (!peek_cached_location(e.path_utf8, e.size, e.mtime_unix, entry.location)) {
        // Background priority: a metadata read waits while the viewer presents
        // (docs/design/18 "Priority"), bounded, and still hears a cancel.
        if (t.services().should_yield) {
          for (int spins = 0; spins < 200 && t.services().should_yield(); ++spins) {
            if (stale()) {
              result = MV_ERR_CANCELLED;
              return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        }
        entry.location = cached_location(e.path_utf8, e.size, e.mtime_unix, t.services().location);
      }
      return visit(user, &entry) != 0;
    });
    if (result != MV_OK) return result;
    if (!walked && walked.error() != status::cancelled) return to_mv(walked.error());
    return MV_OK;
  });
}

// #398: the Local search index's located assets. No file is read: the source
// serves what the index holds, a batch at a time.
mv_status MV_CALL t_locations_of_index(void* host, uint64_t g, mv_addon_location_fn visit, void* user) {
  return guarded([&] {
    if (!visit) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    // Stale also once the add-on is being removed: detach joins this worker.
    if (t.slots().is_stale(t.addon_id(), g)) return MV_ERR_CANCELLED;
    bool stale = false;
    bool stopped = false;  // the add-on's visit returned 0: as locations_in, MV_OK
    std::uint32_t n = 0;
    const index_location_visit each = [&](const mv_addon_location_entry& e) {
      // is_stale takes the registry's lock: ask once every 64 rows.
      if ((n++ & 63u) == 0 && t.slots().is_stale(t.addon_id(), g)) {
        stale = true;
        return false;
      }
      if (!e.path_utf8 || !e.location.has) return true;
      if (visit(user, &e) != 0) return true;
      stopped = true;
      return false;
    };
    const auto& svc = t.services().index_locations;
    // No index attached yet (the pack loads on demand): ask the host to start
    // it and wait for it, a bounded time, while the request is current.
    const expected r =
        svc ? svc(each)
            : each_index_location_or_wait(
                  each, [&] { return !t.slots().is_stale(t.addon_id(), g); }, std::chrono::seconds(60));
    if (!r && r.error() == status::cancelled && t.slots().is_stale(t.addon_id(), g)) return MV_ERR_CANCELLED;
    if (stale) return MV_ERR_CANCELLED;
    if (r || stopped) return MV_OK;
    // Cancelled by neither: the index went mid-walk (the pack is going).
    if (r.error() == status::cancelled) return MV_ERR_NOT_FOUND;
    return to_mv(r.error());
  });
}

// #441: a place term's assets, from the add-on that answers `place:` (Places).
// The caller (the AI pack's search worker) waits here; `visit` with NULL lets
// it stop waiting.
mv_status MV_CALL t_place_matches(void* host, const char* place, mv_addon_path_fn visit, void* user) {
  return guarded([&] {
    if (!place || !visit) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    bool stopped = false;
    const std::function<bool()> keep_going = [&] {
      if (visit(user, nullptr) != 0) return true;
      stopped = true;
      return false;
    };
    const auto& svc = t.services().place_matches;
    auto paths = svc ? svc(place, keep_going) : t.slots().provider_paths("place:", place, keep_going);
    if (stopped) return MV_ERR_CANCELLED;
    if (!paths) return to_mv(paths.error());
    for (const std::string& p : *paths) {
      if (visit(user, p.c_str()) == 0) return MV_ERR_CANCELLED;
    }
    return MV_OK;
  });
}

// #452: a notice (a system notification the hosts draw), the permission ask,
// and keeping the process with every window closed. Tables, never a wait.
mv_status MV_CALL t_notice_post(void* host, const char* notice_id, const mv_addon_notice* n) {
  return guarded([&] {
    if (!notice_id) return MV_ERR_INVALID_ARG;
    std::optional<slot_registry::notice_fields> f;
    if (n) {
      if (n->struct_size < sizeof(mv_addon_notice) || !n->screen_id || !n->title_utf8) return MV_ERR_INVALID_ARG;
      f = slot_registry::notice_fields{n->screen_id, n->title_utf8, str_of(n->body_utf8), str_of(n->action_id),
                                       str_of(n->action_label)};
    }
    host_table& t = self(host);
    return to_mv(t.slots().post_notice(t.addon_id(), notice_id, std::move(f)));
  });
}

mv_status MV_CALL t_notice_authorize(void* host) {
  return guarded([&] {
    host_table& t = self(host);
    return to_mv(t.slots().ask_notice_permission(t.addon_id()));
  });
}

mv_status MV_CALL t_keep_alive(void* host, uint32_t on, const char* screen, const char* label) {
  return guarded([&] {
    if (on && !screen) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    return to_mv(t.slots().keep_alive(t.addon_id(), on != 0, str_of(screen), str_of(label)));
  });
}

mv_status MV_CALL t_keep_menu(void* host, const char* menu_json) {
  return guarded([&] {
    host_table& t = self(host);
    return to_mv(t.slots().keep_menu(t.addon_id(), menu_json ? std::string_view(menu_json) : std::string_view()));
  });
}

mv_status MV_CALL t_busy_post(void* host, const char* what) {
  return guarded([&] {
    host_table& t = self(host);
    return to_mv(t.slots().post_busy(t.addon_id(), str_of(what)));
  });
}

// ---- sound (#297, Enhance slice 4) ----------------------------------------------

struct sound_box {
  std::unique_ptr<sound_stream> s;
  // The Video Editor's cut (sound_keep): what is read is filtered through it.
  keep_ranges keep;
  bool read = false;
  std::uint64_t position = 0;  // frames read from the source so far
  std::vector<float> held;     // kept frames not yet handed out
  bool ended = false;
};

mv_status MV_CALL t_sound_open(void* host, const char* path, uint32_t rate, uint32_t channels,
                               mv_addon_sound_info* info, void** out) {
  return guarded([&] {
    if (!path || !out || rate < 8000 || rate > 192000 || channels > 8) return MV_ERR_INVALID_ARG;
    if (info && info->struct_size < sizeof(mv_addon_sound_info)) return MV_ERR_INVALID_ARG;
    *out = nullptr;
    const auto& fn = self(host).services().open_sound;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto s = fn(path, rate, channels);
    if (!s) return to_mv(s.error());
    if (info) {
      const sound_facts& f = (*s)->facts();
      const uint32_t size = info->struct_size;
      std::memset(info, 0, sizeof *info);
      info->struct_size = size;
      info->channels = f.channels;
      info->sample_rate = f.sample_rate;
      info->source_rate = f.source_rate;
      info->source_channels = f.source_channels;
      info->has_picture = f.has_picture ? 1 : 0;
      info->duration_ms = f.duration_ms;
    }
    auto box = std::make_unique<sound_box>();
    box->s = std::move(*s);
    *out = box.release();
    return MV_OK;
  });
}

mv_status MV_CALL t_sound_read(void*, void* sound, float* out, uint32_t max_frames, uint32_t* frames) {
  return guarded([&] {
    if (!sound || !out || !frames || max_frames == 0) return MV_ERR_INVALID_ARG;
    auto* box = static_cast<sound_box*>(sound);
    box->read = true;
    auto& s = *box->s;
    if (box->keep.active()) {
      // Read the source until enough is kept (or it ends); hand out at most
      // max_frames, keeping the rest for the next call.
      const std::size_t ch = std::max<std::uint32_t>(1, s.facts().channels);
      const std::uint32_t rate = s.facts().sample_rate;
      while (!box->ended && box->held.size() < static_cast<std::size_t>(max_frames) * ch) {
        auto r = s.read(max_frames);
        if (!r) return to_mv(r.error());
        if (r->empty()) {
          box->ended = true;
          break;
        }
        const std::int64_t base_ns = s.first_ms() * 1'000'000;
        box->keep.keep_sound(*r, box->position, base_ns, rate, static_cast<std::uint32_t>(ch), box->held);
        box->position += r->size() / ch;
        const std::uint64_t r1 = std::max<std::uint32_t>(1, rate);
        const auto now_ns = base_ns + static_cast<std::int64_t>(box->position / r1 * 1'000'000'000 +
                                                                box->position % r1 * 1'000'000'000 / r1);
        if (box->keep.past_end(now_ns)) box->ended = true;  // the rest is cut
      }
      const std::size_t n = std::min(box->held.size(), static_cast<std::size_t>(max_frames) * ch);
      std::memcpy(out, box->held.data(), n * sizeof(float));
      box->held.erase(box->held.begin(), box->held.begin() + static_cast<std::ptrdiff_t>(n));
      *frames = static_cast<uint32_t>(n / ch);
      return MV_OK;
    }
    auto r = s.read(max_frames);
    if (!r) return to_mv(r.error());
    const std::size_t ch = std::max<std::uint32_t>(1, s.facts().channels);
    if (r->size() > static_cast<std::size_t>(max_frames) * ch) return MV_ERR_INTERNAL;
    std::memcpy(out, r->data(), r->size() * sizeof(float));
    *frames = static_cast<uint32_t>(r->size() / ch);
    return MV_OK;
  });
}

mv_status MV_CALL t_sound_keep(void*, void* sound, const int64_t* ranges, uint32_t count) {
  return guarded([&] {
    auto* box = static_cast<sound_box*>(sound);
    if (!box || box->read || (count > 0 && !ranges)) return MV_ERR_INVALID_ARG;
    if (count == 0) return MV_OK;
    return box->keep.set(std::span<const std::int64_t>(ranges, std::size_t{count} * 2)) ? MV_OK : MV_ERR_INVALID_ARG;
  });
}

void MV_CALL t_sound_close(void*, void* sound) {
  try {
    delete static_cast<sound_box*>(sound);
  } catch (...) {
  }
}

struct sound_writer_box {
  std::unique_ptr<sound_sink> w;
  std::uint32_t channels = 1;
  bool finished = false;
};

mv_status MV_CALL t_sound_write_open(void* host, const char* source, uint32_t rate, uint32_t channels,
                                     const char* suffix, uint32_t* with_picture, void** out) {
  return guarded([&] {
    if (!source || !suffix || !out || channels < 1 || channels > 8) return MV_ERR_INVALID_ARG;
    *out = nullptr;
    const auto& fn = self(host).services().open_sound_writer;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto w = fn(source, rate, channels, suffix);
    if (!w) return to_mv(w.error());
    if (with_picture) *with_picture = (*w)->with_picture() ? 1 : 0;
    auto box = std::make_unique<sound_writer_box>();
    box->w = std::move(*w);
    box->channels = channels;
    *out = box.release();
    return MV_OK;
  });
}

mv_status MV_CALL t_sound_write(void*, void* writer, const float* pcm, uint32_t frames) {
  return guarded([&] {
    auto* box = static_cast<sound_writer_box*>(writer);
    if (!box || !pcm || box->finished) return MV_ERR_INVALID_ARG;
    if (frames == 0) return MV_OK;
    const auto r = box->w->write(std::span<const float>(pcm, static_cast<std::size_t>(frames) * box->channels));
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_sound_write_finish(void*, void* writer, char* out, uint32_t cap) {
  return guarded([&] {
    auto* box = static_cast<sound_writer_box*>(writer);
    if (!box || box->finished) return MV_ERR_INVALID_ARG;
    box->finished = true;
    auto r = box->w->finish();
    if (!r) return to_mv(r.error());
    return out ? copy_out(*r, out, cap) : MV_OK;
  });
}

void MV_CALL t_sound_write_close(void*, void* writer) {
  try {
    delete static_cast<sound_writer_box*>(writer);
  } catch (...) {
  }
}

// ---- a clip's picture (#297, Enhance slice 5) -------------------------------------

struct frames_box {
  std::unique_ptr<picture_source> s;
  std::vector<std::uint8_t> rgb;
  keep_ranges keep;  // the Video Editor's cut (frames_keep)
  bool read = false;
};

mv_status MV_CALL t_frames_open(void* host, const char* path, mv_addon_frames_info* info, void** out) {
  return guarded([&] {
    if (!path || !out) return MV_ERR_INVALID_ARG;
    if (info && info->struct_size < sizeof(mv_addon_frames_info)) return MV_ERR_INVALID_ARG;
    *out = nullptr;
    const auto& fn = self(host).services().open_frames;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto s = fn(path);
    if (!s) return to_mv(s.error());
    if (info) {
      const picture_facts& f = (*s)->facts();
      const uint32_t size = info->struct_size;
      std::memset(info, 0, sizeof *info);
      info->struct_size = size;
      info->width = f.width;
      info->height = f.height;
      info->rotation = f.rotation;
      info->hdr = f.hdr ? 1 : 0;
      info->fps = f.fps;
      info->duration_ms = f.duration_ms;
      info->frame_count = f.frame_count;
    }
    auto box = std::make_unique<frames_box>();
    box->s = std::move(*s);
    *out = box.release();
    return MV_OK;
  });
}

mv_status MV_CALL t_frames_read(void*, void* frames, uint8_t* out, uint64_t cap, int64_t* pts_us, uint32_t* got) {
  return guarded([&] {
    auto* box = static_cast<frames_box*>(frames);
    if (!box || !out || !got) return MV_ERR_INVALID_ARG;
    const picture_facts& f = box->s->facts();
    if (cap < static_cast<uint64_t>(f.width) * f.height * 3) return MV_ERR_INVALID_ARG;
    box->read = true;
    std::int64_t t = 0;
    auto more = box->s->next(box->rgb, t);
    if (!more) return to_mv(more.error());
    if (box->keep.active()) {
      // Frames in a cut are decoded and dropped; past the last piece, the end.
      std::optional<std::int64_t> program;
      while (*more && !(program = box->keep.program_of(t * 1000))) {
        if (box->keep.past_end(t * 1000)) {
          *more = false;
          break;
        }
        more = box->s->next(box->rgb, t);
        if (!more) return to_mv(more.error());
      }
      if (*more) t = *program / 1000;
    }
    *got = *more ? 1 : 0;
    if (*more) {
      if (box->rgb.size() > cap) return MV_ERR_INTERNAL;
      std::memcpy(out, box->rgb.data(), box->rgb.size());
      if (pts_us) *pts_us = t;
    }
    return MV_OK;
  });
}

mv_status MV_CALL t_frames_keep(void*, void* frames, const int64_t* ranges, uint32_t count) {
  return guarded([&] {
    auto* box = static_cast<frames_box*>(frames);
    if (!box || box->read || (count > 0 && !ranges)) return MV_ERR_INVALID_ARG;
    if (count == 0) return MV_OK;
    return box->keep.set(std::span<const std::int64_t>(ranges, std::size_t{count} * 2)) ? MV_OK : MV_ERR_INVALID_ARG;
  });
}

void MV_CALL t_frames_close(void*, void* frames) {
  try {
    delete static_cast<frames_box*>(frames);
  } catch (...) {
  }
}

struct clip_writer_box {
  std::unique_ptr<picture_sink> w;
  std::uint32_t channels = 0;
  bool finished = false;
};

mv_status MV_CALL t_clip_write_open(void* host, const char* source, const mv_addon_clip_out* o, void** out) {
  return guarded([&] {
    if (!source || !o || !out || o->struct_size < sizeof(mv_addon_clip_out) || !o->suffix_ascii) {
      return MV_ERR_INVALID_ARG;
    }
    *out = nullptr;
    const auto& fn = self(host).services().open_clip_writer;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    picture_out po;
    po.width = o->width;
    po.height = o->height;
    po.sound_rate = o->sound_rate;
    po.sound_channels = o->sound_channels;
    po.suffix = o->suffix_ascii;
    auto w = fn(source, po);
    if (!w) return to_mv(w.error());
    auto box = std::make_unique<clip_writer_box>();
    box->w = std::move(*w);
    box->channels = o->sound_rate ? o->sound_channels : 0;
    *out = box.release();
    return MV_OK;
  });
}

mv_status MV_CALL t_clip_write_frame(void*, void* writer, const uint8_t* rgb, uint32_t stride, int64_t pts_us) {
  return guarded([&] {
    auto* box = static_cast<clip_writer_box*>(writer);
    if (!box || !rgb || box->finished) return MV_ERR_INVALID_ARG;
    const auto r = box->w->write_frame(rgb, stride, pts_us);
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_clip_write_sound(void*, void* writer, const float* pcm, uint32_t frames) {
  return guarded([&] {
    auto* box = static_cast<clip_writer_box*>(writer);
    if (!box || !pcm || box->finished || box->channels == 0) return MV_ERR_INVALID_ARG;
    if (frames == 0) return MV_OK;
    const auto r = box->w->write_sound(std::span<const float>(pcm, static_cast<std::size_t>(frames) * box->channels));
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_clip_write_finish(void*, void* writer, char* out, uint32_t cap) {
  return guarded([&] {
    auto* box = static_cast<clip_writer_box*>(writer);
    if (!box || box->finished) return MV_ERR_INVALID_ARG;
    box->finished = true;
    auto r = box->w->finish();
    if (!r) return to_mv(r.error());
    return out ? copy_out(*r, out, cap) : MV_OK;
  });
}

void MV_CALL t_clip_write_close(void*, void* writer) {
  try {
    delete static_cast<clip_writer_box*>(writer);
  } catch (...) {
  }
}

// ---- a photo (#297, Enhance slice 3) ------------------------------------------------

struct still_box {
  rgb_image img;
  rgb16_image img16;  // still_open_as_shot with MV_ADDON_STILL_SCENE_LINEAR
};

mv_status MV_CALL t_still_open(void* host, const char* path, mv_addon_still_info* info, void** out) {
  return guarded([&] {
    if (!path || !out) return MV_ERR_INVALID_ARG;
    if (info && info->struct_size < sizeof(mv_addon_still_info)) return MV_ERR_INVALID_ARG;
    *out = nullptr;
    const auto& fn = self(host).services().full_still;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto img = fn(path);
    if (!img) return to_mv(img.error());
    if (info) {
      info->width = img->width;
      info->height = img->height;
    }
    auto box = std::make_unique<still_box>();
    box->img = std::move(*img);
    *out = box.release();
    return MV_OK;
  });
}

mv_status MV_CALL t_still_pixels(void*, void* still, uint8_t* out, uint64_t cap) {
  return guarded([&] {
    auto* box = static_cast<still_box*>(still);
    if (!box || !out || !box->img16.rgb.empty()) return MV_ERR_INVALID_ARG;
    if (cap < box->img.rgb.size()) return MV_ERR_INVALID_ARG;
    std::memcpy(out, box->img.rgb.data(), box->img.rgb.size());
    return MV_OK;
  });
}

mv_status MV_CALL t_still_open_as_shot(void* host, const char* path, uint32_t flags, mv_addon_still_info* info,
                                      void** out) {
  return guarded([&] {
    if (!path || !out || (flags & ~MV_ADDON_STILL_SCENE_LINEAR) != 0) return MV_ERR_INVALID_ARG;
    if (info && info->struct_size < sizeof(mv_addon_still_info)) return MV_ERR_INVALID_ARG;
    *out = nullptr;
    auto box = std::make_unique<still_box>();
    if (flags & MV_ADDON_STILL_SCENE_LINEAR) {
      const auto& fn = self(host).services().still_scene_linear;
      if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
      auto img = fn(path);
      if (!img) return to_mv(img.error());
      box->img16 = std::move(*img);
      if (info) {
        info->width = box->img16.width;
        info->height = box->img16.height;
        info->reserved = 16;
      }
    } else {
      const auto& fn = self(host).services().still_as_shot;
      if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
      auto img = fn(path);
      if (!img) return to_mv(img.error());
      box->img = std::move(*img);
      if (info) {
        info->width = box->img.width;
        info->height = box->img.height;
        info->reserved = 8;
      }
    }
    *out = box.release();
    return MV_OK;
  });
}

mv_status MV_CALL t_still_pixels16(void*, void* still, uint16_t* out, uint64_t cap) {
  return guarded([&] {
    auto* box = static_cast<still_box*>(still);
    if (!box || !out || box->img16.rgb.empty()) return MV_ERR_INVALID_ARG;
    if (cap < box->img16.rgb.size()) return MV_ERR_INVALID_ARG;
    std::memcpy(out, box->img16.rgb.data(), box->img16.rgb.size() * sizeof(std::uint16_t));
    return MV_OK;
  });
}

void MV_CALL t_still_close(void*, void* still) {
  try {
    delete static_cast<still_box*>(still);
  } catch (...) {
  }
}

mv_status MV_CALL t_still_mask(void* host, const char* path, float* out, uint32_t cap, uint32_t* count) {
  return guarded([&] {
    if (!path || !count || (cap > 0 && !out)) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().still_mask;
    const std::vector<float> dabs = fn ? fn(path) : std::vector<float>{};
    *count = static_cast<uint32_t>(dabs.size() / 3);
    const std::size_t n = std::min<std::size_t>(cap, *count) * 3;
    if (n > 0) std::memcpy(out, dabs.data(), n * sizeof(float));
    return MV_OK;
  });
}

mv_status MV_CALL t_still_faces(void* host, const uint8_t* rgb, uint32_t w, uint32_t h, uint32_t stride,
                                const uint8_t* other, char* out, uint32_t cap, uint32_t* needed) {
  return guarded([&] {
    if (!rgb || !needed || w == 0 || h == 0 || w > 16384 || h > 16384 ||
        std::uint64_t{w} * h > 100'000'000ull || stride < w * 3 || (cap > 0 && !out)) {
      return MV_ERR_INVALID_ARG;
    }
    const auto& fn = self(host).services().still_faces;
    if (!fn) return MV_ERR_NOT_FOUND;
    auto r = fn(rgb, w, h, stride, other);
    if (!r) return static_cast<mv_status>(r.error());
    *needed = static_cast<uint32_t>(r->size() + 1);
    if (cap < *needed) return MV_ERR_INVALID_ARG;
    std::memcpy(out, r->data(), r->size());
    out[r->size()] = '\0';
    return MV_OK;
  });
}

mv_status MV_CALL t_still_extend(void* host, const char* path, float* out) {
  return guarded([&] {
    if (!path || !out) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().still_extend;
    const std::array<float, 4> f = fn ? fn(path) : std::array<float, 4>{};
    std::memcpy(out, f.data(), sizeof(float) * 4);
    return MV_OK;
  });
}

mv_status MV_CALL t_jpeg_shrink(void* host, const uint8_t* jpeg, uint64_t size, uint32_t max_edge, uint32_t quality,
                                uint8_t* out, uint64_t capacity, uint64_t* out_size) {
  return guarded([&] {
    if (!jpeg || size == 0 || !out_size || max_edge < 8 || max_edge > 512 || quality < 1 || quality > 100) {
      return MV_ERR_INVALID_ARG;
    }
    const auto& fn = self(host).services().jpeg_shrink;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto made = fn(std::span<const std::uint8_t>(jpeg, static_cast<std::size_t>(size)), max_edge, quality);
    if (!made) return to_mv(made.error());
    *out_size = static_cast<uint64_t>(made->size());
    if (!out || made->size() > capacity) return MV_ERR_INVALID_ARG;
    std::memcpy(out, made->data(), made->size());
    return MV_OK;
  });
}

mv_status MV_CALL t_jpeg_face_crop(void* host, const uint8_t* jpeg, uint64_t size, const float box[4], uint32_t max_edge,
                                   uint32_t quality, uint8_t* out, uint64_t capacity, uint64_t* out_size) {
  return guarded([&] {
    if (!jpeg || size == 0 || !box || !out_size || max_edge < 8 || max_edge > 512 || quality < 1 || quality > 100) {
      return MV_ERR_INVALID_ARG;
    }
    const auto& fn = self(host).services().jpeg_face_crop;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto made = fn(std::span<const std::uint8_t>(jpeg, static_cast<std::size_t>(size)), {box[0], box[1], box[2], box[3]},
                   max_edge, quality);
    if (!made) return to_mv(made.error());
    *out_size = static_cast<uint64_t>(made->size());
    if (!out || made->size() > capacity) return MV_ERR_INVALID_ARG;
    std::memcpy(out, made->data(), made->size());
    return MV_OK;
  });
}

mv_status MV_CALL t_jpeg_sensitive_blur(void* host, const uint8_t* jpeg, uint64_t size, uint8_t* out, uint64_t capacity,
                                        uint64_t* out_size) {
  return guarded([&] {
    if (!jpeg || size == 0 || !out_size) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().jpeg_sensitive_blur;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto made = fn(std::span<const std::uint8_t>(jpeg, static_cast<std::size_t>(size)));
    if (!made) return to_mv(made.error());
    *out_size = static_cast<uint64_t>(made->size());
    if (!out || made->size() > capacity) return MV_ERR_INVALID_ARG;
    std::memcpy(out, made->data(), made->size());
    return MV_OK;
  });
}

mv_status MV_CALL t_face_hints(void* host, const char* path, mv_addon_face_hint* out, uint32_t capacity,
                               uint32_t* out_count) {
  return guarded([&] {
    if (!path || !out_count || (capacity > 0 && !out)) return MV_ERR_INVALID_ARG;
    *out_count = 0;
    const auto& fn = self(host).services().face_hints;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    const std::vector<mv_addon_face_hint> hints = fn(path);
    const std::size_t n = std::min<std::size_t>(hints.size(), capacity);
    if (n > 0) std::memcpy(out, hints.data(), n * sizeof(mv_addon_face_hint));
    *out_count = static_cast<uint32_t>(n);
    return MV_OK;
  });
}

mv_status MV_CALL t_tag_values(void* host, const char* path, const char* const* keys, uint32_t count, char* out,
                              uint32_t capacity, uint32_t* needed) {
  return guarded([&] {
    if (!path || !needed || (count > 0 && !keys) || count > 64 || (capacity > 0 && !out)) return MV_ERR_INVALID_ARG;
    *needed = 0;
    const auto& fn = self(host).services().tag_values;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    std::vector<std::string> wanted;
    wanted.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      if (!keys[i]) return MV_ERR_INVALID_ARG;
      wanted.emplace_back(keys[i]);
    }
    auto json = fn(path, wanted);
    if (!json) return to_mv(json.error());
    *needed = static_cast<uint32_t>(json->size() + 1);
    if (!out || capacity < *needed) return MV_ERR_INVALID_ARG;
    std::memcpy(out, json->c_str(), json->size() + 1);
    return MV_OK;
  });
}

mv_status MV_CALL t_still_write_merged(void* host, const mv_addon_merge_out* m, char* out, uint32_t cap) {
  return guarded([&] {
    if (!m || m->struct_size < sizeof(mv_addon_merge_out) || !m->pixels || !m->sources_utf8 || !m->suffix_ascii ||
        !m->kind_ascii || m->width == 0 || m->height == 0 || m->width > 65535 || m->height > 65535 ||
        (m->channels != 3 && m->channels != 4) || m->stride < m->width * m->channels || m->source_count < 2 ||
        m->source_count > 256) {
      return MV_ERR_INVALID_ARG;
    }
    const auto& fn = self(host).services().write_merged;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    merged_still img;
    img.width = m->width;
    img.height = m->height;
    img.channels = m->channels;
    const std::size_t row = static_cast<std::size_t>(m->width) * m->channels;
    img.pixels.resize(row * m->height);
    for (uint32_t y = 0; y < m->height; ++y) {
      std::memcpy(img.pixels.data() + y * row, m->pixels + static_cast<std::size_t>(y) * m->stride, row);
    }
    for (uint32_t i = 0; i < m->source_count; ++i) {
      if (!m->sources_utf8[i]) return MV_ERR_INVALID_ARG;
      img.sources.emplace_back(m->sources_utf8[i]);
    }
    img.suffix = m->suffix_ascii;
    img.kind = m->kind_ascii;
    auto r = fn(img);
    if (!r) return to_mv(r.error());
    return out ? copy_out(*r, out, cap) : MV_OK;
  });
}

mv_status MV_CALL t_addon_request(void* host, const char* addon_id, const char* method, const char* request_json,
                                  mv_addon_reply_fn reply, void* user) {
  return guarded([&] {
    if (!addon_id || !method || !reply) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    const std::string json = request_json ? request_json : "{}";
    auto got = t.services().addon_request ? t.services().addon_request(addon_id, method, json)
                                          : t.slots().addon_request(addon_id, t.addon_id(), method, json);
    if (!got) return to_mv(got.error());
    reply(user, got->c_str());
    return MV_OK;
  });
}

uint32_t MV_CALL t_ai_models_held(void* host) {
  return self(host).services().ai_hold_models ? 1u : 0u;
}

mv_status MV_CALL t_thumbnail_make(void* host, const char* path, int64_t pts_ms, uint8_t* out, uint64_t capacity,
                                   uint64_t* out_size) {
  return guarded([&] {
    if (!path || !out_size) return MV_ERR_INVALID_ARG;
    const auto& fn = self(host).services().thumbnail_make;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto made = fn(path, pts_ms);
    if (!made) return to_mv(made.error());
    *out_size = static_cast<uint64_t>(made->size());
    if (!out || made->size() > capacity) return MV_ERR_INVALID_ARG;
    std::memcpy(out, made->data(), made->size());
    return MV_OK;
  });
}

// docs/plans/phone-access-addon.md §2: Local search's catalogue, for Phone access.
mv_status MV_CALL t_catalogue_publish(void*, const char* destination) {
  return guarded([&] {
    if (!destination) return MV_ERR_INVALID_ARG;
    const expected r = catalogue::publish(destination);
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_catalogue_cancel(void*) {
  return guarded([&] {
    const expected r = catalogue::cancel();
    return r ? MV_OK : to_mv(r.error());
  });
}

mv_status MV_CALL t_catalogue_json(void*, char* out, uint32_t capacity, uint32_t* out_size) {
  return guarded([&] {
    if (!out_size) return MV_ERR_INVALID_ARG;
    auto r = catalogue::json();
    if (!r) return to_mv(r.error());
    const auto need = static_cast<uint32_t>(r->size() + 1);
    *out_size = need;
    if (!out || capacity < need) return MV_ERR_INVALID_ARG;
    std::memcpy(out, r->c_str(), need);
    return MV_OK;
  });
}

mv_status MV_CALL t_place_labels(void* host, const mv_addon_route_point* points, uint32_t count,
                                 mv_addon_label_fn visit, void* user) {
  return guarded([&] {
    if ((!points && count != 0) || !visit) return MV_ERR_INVALID_ARG;
    host_table& t = self(host);
    std::vector<std::pair<double, double>> at;
    at.reserve(count);
    for (uint32_t i = 0; i < count; ++i) at.emplace_back(points[i].lat, points[i].lon);
    std::vector<std::string> labels;
    if (const auto& fn = t.services().place_labels) {
      auto got = fn(at);
      if (!got) return to_mv(got.error());
      labels = std::move(*got);
    } else if (const expected got = t.slots().provider_labels("place:", at, labels); !got) {
      return to_mv(got.error());
    }
    for (uint32_t i = 0; i < count && i < labels.size(); ++i) {
      if (visit(user, i, labels[i].c_str()) == 0) return MV_ERR_CANCELLED;
    }
    return MV_OK;
  });
}

mv_status MV_CALL t_still_write(void* host, const char* source, const uint8_t* rgb, uint32_t w, uint32_t h,
                                uint32_t stride, const char* suffix, char* out, uint32_t cap) {
  return guarded([&] {
    if (!source || !rgb || !suffix || w == 0 || h == 0 || w > 65535 || h > 65535 || stride < w * 3) {
      return MV_ERR_INVALID_ARG;
    }
    const auto& fn = self(host).services().write_still;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    rgb_image img;
    img.width = w;
    img.height = h;
    img.rgb.resize(static_cast<std::size_t>(w) * h * 3);
    for (uint32_t y = 0; y < h; ++y) {
      std::memcpy(img.rgb.data() + static_cast<std::size_t>(y) * w * 3, rgb + static_cast<std::size_t>(y) * stride,
                  static_cast<std::size_t>(w) * 3);
    }
    auto r = fn(source, img, suffix);
    if (!r) return to_mv(r.error());
    return out ? copy_out(*r, out, cap) : MV_OK;
  });
}

// #606: the last routes asked for, by path + size + mtime + cap. Places asks
// for the file on screen on every info request (a theme change, a settings
// change), and search asks again for a clip a later query passes over; the
// telemetry read is a few hundred small reads, so a repeat is a lookup.
struct route_entry {
  std::string path;
  std::uint64_t size = 0;
  std::int64_t mtime = 0;
  std::uint32_t cap = 0;
  std::vector<mv_addon_route_point> points;
};
std::mutex& route_cache_m() {
  static std::mutex m;
  return m;
}
std::vector<route_entry>& route_cache() {
  static std::vector<route_entry> c;  // most recent last
  return c;
}
constexpr std::size_t kRouteCacheEntries = 32;

mv_status MV_CALL t_route_of(void* host, const char* path, mv_addon_route_point* out, uint32_t capacity,
                             uint32_t* out_count) {
  return guarded([&] {
    if (!path || !out_count || (capacity > 0 && !out)) return MV_ERR_INVALID_ARG;
    *out_count = 0;
    if (capacity == 0) return MV_OK;
    const auto& fn = self(host).services().route;
    if (!fn) return MV_ERR_UNSUPPORTED_FORMAT;
    auto st = io::stat_path(path);
    if (!st || st->is_directory) return MV_ERR_IO;
    const auto give = [&](const std::vector<mv_addon_route_point>& pts) {
      const auto n = static_cast<uint32_t>(std::min<std::size_t>(pts.size(), capacity));
      std::copy_n(pts.begin(), n, out);
      *out_count = n;
      return MV_OK;
    };
    {
      std::lock_guard lock(route_cache_m());
      auto& c = route_cache();
      for (auto it = c.begin(); it != c.end(); ++it) {
        if (it->path == path && it->size == st->size && it->mtime == st->mtime_unix && it->cap == capacity) {
          route_entry e = std::move(*it);
          c.erase(it);
          c.push_back(std::move(e));
          return give(c.back().points);
        }
      }
    }
    // Read outside the lock: another add-on's ask for another file goes on.
    auto r = fn(path, capacity);
    if (!r) return to_mv(r.error());
    std::lock_guard lock(route_cache_m());
    auto& c = route_cache();
    if (c.size() >= kRouteCacheEntries) c.erase(c.begin());
    c.push_back(route_entry{path, st->size, st->mtime_unix, capacity, std::move(*r)});
    return give(c.back().points);
  });
}

void MV_CALL t_log(void*, int32_t, const char*) {
  // Deliberately nowhere yet: an add-on's messages are for a developer's
  // debugger, and the app has no log file that could leak a name (rule 6).
}

}  // namespace

host_table::host_table(host_services services) : svc_(std::move(services)) {
  api_.struct_size = sizeof(mv_host_api);
  api_.host_api = MV_ADDON_HOST_API;
  api_.host = this;
  api_.walk_files = &t_walk;
  api_.stat_file = &t_stat;
  api_.make_directories = &t_mkdirs;
  api_.remove_file = &t_remove;
  api_.hash_file = &t_hash;
  api_.copy_verified = &t_copy;
  api_.write_new_file = &t_write_new;
  api_.volume_of = &t_volume_of;
  api_.list_volumes = &t_list_volumes;
  api_.eject_volume = &t_eject;
  api_.watch_volumes = &t_watch;
  api_.capture_info = &t_capture;
  api_.pair_names = &t_pair;
  api_.thumbnail_path = &t_thumbnail;
  api_.should_yield = &t_should_yield;
  api_.post_event = &t_post;
  api_.next_correlation_id = &t_corr;
  api_.data_dir = &t_data_dir;
  api_.default_library_dir = &t_library;
  api_.log = &t_log;
  api_.decode_still_rgb = &t_still_rgb;
  api_.sampler_open = &t_sampler_open;
  api_.sampler_next = &t_sampler_next;
  api_.sampler_close = &t_sampler_close;
  api_.video_frame_rgb = &t_video_frame;
  api_.moment_thumbnail = &t_moment_thumb;
  api_.piece_dir = &t_piece_dir;
  api_.audio_open = &t_audio_open;
  api_.audio_read = &t_audio_read;
  api_.audio_close = &t_audio_close;
  api_.thumbnail_jpeg = &t_thumbnail_jpeg;
  api_.thumbnail_store_jpeg = &t_thumbnail_store_jpeg;
  api_.recycle_file = svc_.recycle ? &t_recycle : nullptr;
  api_.walk_files2 = &t_walk2;
  api_.settings_get = &t_settings_get;
  api_.screen_post = &t_screen_post;
  api_.screen_diff = &t_screen_diff;
  api_.surface_post = &t_surface_post;
  api_.search_post = &t_search_post;
  api_.search_progress = &t_search_progress;
  api_.is_stale = &t_is_stale;
  api_.badges_post = &t_badges_post;
  api_.status_post = &t_status_post;
  api_.screen_show = &t_screen_show;
  api_.location_of = &t_location_of;
  api_.locations_in = &t_locations_in;
  api_.tag_facts = svc_.tag_facts ? &t_tag_facts : nullptr;
  api_.read_cues = svc_.read_cues ? &t_read_cues : nullptr;
  api_.document_text = svc_.document_text ? &t_document_text : nullptr;
  // Always set: whether an index is attached changes while the add-on runs
  // (MV_ERR_NOT_FOUND meanwhile).
  api_.locations_of_index = &t_locations_of_index;
  // Always set too: whether Places is loaded changes while the add-on runs.
  api_.place_matches = &t_place_matches;
  api_.notice_post = &t_notice_post;
  api_.notice_authorize = &t_notice_authorize;
  api_.keep_alive = &t_keep_alive;
  api_.busy_post = &t_busy_post;
  if (svc_.open_sound) {
    api_.sound_open = &t_sound_open;
    api_.sound_read = &t_sound_read;
    api_.sound_close = &t_sound_close;
    api_.sound_keep = &t_sound_keep;
  }
  if (svc_.open_sound_writer) {
    api_.sound_write_open = &t_sound_write_open;
    api_.sound_write = &t_sound_write;
    api_.sound_write_finish = &t_sound_write_finish;
    api_.sound_write_close = &t_sound_write_close;
  }
  if (svc_.open_frames) {
    api_.frames_open = &t_frames_open;
    api_.frames_read = &t_frames_read;
    api_.frames_close = &t_frames_close;
    api_.frames_keep = &t_frames_keep;
  }
  if (svc_.open_clip_writer) {
    api_.clip_write_open = &t_clip_write_open;
    api_.clip_write_frame = &t_clip_write_frame;
    api_.clip_write_sound = &t_clip_write_sound;
    api_.clip_write_finish = &t_clip_write_finish;
    api_.clip_write_close = &t_clip_write_close;
  }
  if (svc_.full_still) {
    api_.still_open = &t_still_open;
    api_.still_pixels = &t_still_pixels;
    api_.still_close = &t_still_close;
  }
  if (svc_.write_still) api_.still_write = &t_still_write;
  api_.open_item = &t_open_item;
  if (svc_.route) api_.route_of = &t_route_of;  // #606
  api_.watch_tree = &t_watch_tree;
  if (svc_.still_mask) api_.still_mask = &t_still_mask;
  api_.open_list = &t_open_list;  // 0.38
  if (svc_.still_faces) api_.still_faces = &t_still_faces;  // edit-refresh S10
  if (svc_.still_extend) api_.still_extend = &t_still_extend;  // edit-refresh S6
  api_.keep_menu = &t_keep_menu;  // 0.40
  if (svc_.jpeg_shrink) api_.jpeg_shrink = &t_jpeg_shrink;      // the phone's catalogue
  api_.place_labels = &t_place_labels;
  api_.addon_request = &t_addon_request;
  if (svc_.thumbnail_make) api_.thumbnail_make = &t_thumbnail_make;
  api_.catalogue_publish = &t_catalogue_publish;
  api_.catalogue_cancel = &t_catalogue_cancel;
  api_.catalogue_json = &t_catalogue_json;
  api_.ai_models_held = &t_ai_models_held;
  if (svc_.jpeg_face_crop) api_.jpeg_face_crop = &t_jpeg_face_crop;  // the phone's People covers
  if (svc_.face_hints) api_.face_hints = &t_face_hints;  // People: faces the camera marked
  if (svc_.jpeg_sensitive_blur) api_.jpeg_sensitive_blur = &t_jpeg_sensitive_blur;  // #833: shared packs
  if (svc_.trash_item) api_.trash_item = &t_trash_item;              // #832 S3: Clear-out
  if (svc_.put_back_item) api_.put_back_item = &t_put_back_item;
  if (svc_.note_deleted_photos) api_.note_deleted_photos = &t_note_deleted_photos;  // #832 S4
  if (svc_.still_as_shot || svc_.still_scene_linear) {  // Enhance's merge tools
    api_.still_open_as_shot = &t_still_open_as_shot;
    api_.still_pixels16 = &t_still_pixels16;
    api_.still_close = &t_still_close;
    api_.still_pixels = &t_still_pixels;
  }
  if (svc_.tag_values) api_.tag_values = &t_tag_values;
  if (svc_.write_merged) api_.still_write_merged = &t_still_write_merged;
}

void host_table::set_negotiated(std::uint32_t version) noexcept { api_.host_api = version; }

host_table::~host_table() {
  stop_watch();
  stop_trees();
}

void host_table::stop_trees() noexcept {
  std::lock_guard control(trees.control);
  {
    std::lock_guard lock(trees.m);
    trees.cb = nullptr;
    trees.user = nullptr;
  }
  // Not under `m`: stop() drains the watcher thread, which may be inside
  // on_io_tree waiting for `m`.
  trees.watcher.stop();
}

void host_table::stop_watch() noexcept {
  std::lock_guard control(watch.control);
  {
    std::lock_guard lock(watch.m);
    watch.cb = nullptr;
    watch.user = nullptr;
  }
  // Not under `m`: stop() drains the watcher thread, which may be inside
  // on_io_volume waiting for `m`.
  if (watch.running) watch.watcher.stop();
  watch.running = false;
}

// ---------------------------------------------------------------------------

shared_library::~shared_library() { close(); }

shared_library::shared_library(shared_library&& other) noexcept : handle_(other.handle_) {
  other.handle_ = nullptr;
}

shared_library& shared_library::operator=(shared_library&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = other.handle_;
    other.handle_ = nullptr;
  }
  return *this;
}

loaded_addon::~loaded_addon() {
  // Its screens and slots go first: on return the registry's worker is not
  // inside the add-on and never will be again (docs/design/25: removing an
  // add-on removes every item, no restart).
  if (slots_) slots_->detach(info_.id);
  // The add-on stops its threads before its code goes away, and the host
  // table (whose thunks it calls) outlives both.
  if (api_.shutdown && api_.addon) api_.shutdown(api_.addon);
  // An add-on that left its volume or tree callback registered must not be
  // called after its code is unmapped.
  if (table_) {
    table_->stop_watch();
    table_->stop_trees();
  }
  lib_.close();
  table_.reset();
}

const void* loaded_addon::query(const char* interface_id) const noexcept {
  return api_.query && api_.addon ? api_.query(api_.addon, interface_id) : nullptr;
}

result<std::unique_ptr<loaded_addon>> loaded_addon::load(const store& s, const std::string& id,
                                                         host_services services, const char* entry) {
  MV_TRY(installed info, s.find(id));
  if (info.state == install_state::needs_update) return err(status::unsupported_format);
  if (info.state != install_state::ok) return err(status::corrupt);
  if (services.data_dir.empty()) services.data_dir = info.data_dir;
  if (!services.piece_dir) {
    // Only this add-on's own verified pieces; a store copy is a root, a key
    // and a version, and every call re-verifies (docs/design/18 verify-before-load).
    services.piece_dir = [s, parent = info.id](const std::string& piece) -> result<std::string> {
      MV_TRY(installed p, s.find(piece));
      if (p.m.part_of != parent) return err(status::invalid_arg);
      if (p.state != install_state::ok) return err(status::corrupt);
      return p.dir;
    };
  }
  if (!services.setting) {
    // Its own page only: the id and the page are the verified manifest's.
    services.setting = [id = info.m.id, page = info.m.settings](const std::string& key)
        -> result<std::string> {
      MV_TRY(settings_values values, default_settings_values());
      return values.value_json(id, /*publisher: the app's own*/ "", page, key);
    };
  }
  std::unique_ptr<loaded_addon> out(new loaded_addon());
  out->info_ = info;
  out->table_ = std::make_unique<host_table>(std::move(services));
  out->table_->set_addon_id(info.id);
  // The newest table both sides know (mediaviewer_addon.h "Negotiation").
  const std::uint32_t version = negotiated_host_api(info.m, MV_ADDON_HOST_API);
  out->table_->set_negotiated(version);
  MV_TRY(shared_library lib,
         shared_library::open(io::join_path(info.dir, io::native_relative(info.m.native))));
  out->lib_ = std::move(lib);
  if (!entry) return err(status::invalid_arg);
  auto get = reinterpret_cast<mv_addon_get_fn>(out->lib_.symbol(entry));
  if (!get) {
    // The one export missing is a broken add-on; another door missing is an
    // add-on older than the host asking for it.
    return err(std::string_view(entry) == MV_ADDON_ENTRY_SYMBOL ? status::corrupt : status::unsupported_format);
  }
  mv_addon_api api{};
  const mv_status st = get(version, out->table_->api(), &api);
  if (st != MV_OK) return err(static_cast<status>(st));
  if (api.struct_size < sizeof(mv_addon_api) || !api.query || !api.shutdown) {
    if (api.shutdown && api.addon) api.shutdown(api.addon);
    return err(status::corrupt);
  }
  out->api_ = api;
  // Screens and slots (docs/design/25 §7): resolved once, here, on the loader's
  // thread. Only for a table that carries the v3 calls the add-on answers with.
  if (!info.m.slots.empty() && version >= kSlotsHostApi) {
    if (const auto* table = static_cast<const mv_addon_slots*>(out->query(MV_SLOTS_INTERFACE))) {
      slot_registry& reg = out->table_->slots();
      contributions c = info.m.slots;
      for (const manifest_command& cmd : info.m.commands) c.commands.push_back(cmd.id);
      if (reg.attach(info.id, info.m.name, std::move(c), native_slot_client(api.addon, table, static_cast<const mv_addon_place_labels*>(out->query(MV_PLACE_LABELS_INTERFACE)), static_cast<const mv_addon_request_api*>(out->query(MV_REQUEST_INTERFACE))), info.dir) ==
          status::ok) {
        out->slots_ = &reg;
      }
    }
  }
  return out;
}

void forget_outside_data(const store& s, const std::string& id) noexcept {
  try {
    auto info = s.find(id);
    // Verify before load, as load() does: never run a changed library.
    if (!info || info->state != install_state::ok || info->m.native.empty()) return;
    auto lib = shared_library::open(io::join_path(info->dir, io::native_relative(info->m.native)));
    if (!lib) return;
    auto forget = reinterpret_cast<mv_addon_forget_fn>(lib->symbol(MV_ADDON_FORGET_SYMBOL));
    if (forget) (void)forget(info->data_dir.c_str());
  } catch (...) {
  }
}

void tell_removed(const store& s, const std::string& id, bool keep_data) noexcept {
  try {
    auto info = s.find(id);
    if (!info || info->state != install_state::ok || info->m.native.empty()) return;
    auto lib = shared_library::open(io::join_path(info->dir, io::native_relative(info->m.native)));
    if (!lib) return;
    auto removed = reinterpret_cast<mv_addon_removed_fn>(lib->symbol(MV_ADDON_REMOVED_SYMBOL));
    if (removed) (void)removed(info->data_dir.c_str(), keep_data ? 1u : 0u);
  } catch (...) {
  }
}

// ---- Quit ------------------------------------------------------------------------

namespace {

// Heap-held and never freed: a stop thread may still finish, and the host's
// exit guard may still ask, once static destructors have begun.
struct exit_state {
  std::mutex m;
  std::condition_variable cv;
  int stopping = 0;   // stop_for_exit threads not yet finished
  int abandoned = 0;  // left running for the exit
};

exit_state& exits() {
  static exit_state* const s = new exit_state;
  return *s;
}

}  // namespace

void stop_for_exit(std::unique_ptr<loaded_addon> addon) noexcept {
  if (!addon) return;
  exit_state& s = exits();
  {
    std::lock_guard lock(s.m);
    ++s.stopping;
  }
  loaded_addon* raw = addon.release();
  try {
    std::thread([raw] {
      delete raw;  // the add-on's shutdown (joins its threads), then its library
      exit_state& st = exits();
      std::lock_guard lock(st.m);
      --st.stopping;
      st.cv.notify_all();
    }).detach();
  } catch (...) {
    // No thread to stop it on: it runs until the exit reclaims it.
    std::lock_guard lock(s.m);
    --s.stopping;
    ++s.abandoned;
  }
}

void abandon_for_exit(std::unique_ptr<loaded_addon> addon) noexcept {
  if (!addon) return;
  (void)addon.release();
  exit_state& s = exits();
  std::lock_guard lock(s.m);
  ++s.abandoned;
}

bool wait_stopped_for_exit(std::chrono::steady_clock::time_point deadline) noexcept {
  exit_state& s = exits();
  std::unique_lock lock(s.m);
  (void)s.cv.wait_until(lock, deadline, [&] { return s.stopping == 0; });
  return s.stopping == 0 && s.abandoned == 0;
}

bool running_at_exit() noexcept {
  exit_state& s = exits();
  std::lock_guard lock(s.m);
  return s.stopping != 0 || s.abandoned != 0;
}

}  // namespace mv::addon
