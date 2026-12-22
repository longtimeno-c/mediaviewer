// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/ai/host.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace mv::ai {
namespace {

int32_t MV_CALL walk_thunk(void* user, const mv_addon_file_entry* e) {
  const auto* fn = static_cast<const std::function<bool(const host::entry&)>*>(user);
  host::entry x;
  x.path = e->path_utf8 ? e->path_utf8 : "";
  x.size = e->size;
  x.mtime = e->mtime_unix;
  return (*fn)(x) ? 1 : 0;
}

int32_t MV_CALL walk2_thunk(void* user, const mv_addon_file_entry2* e) {
  const auto* fn = static_cast<const std::function<bool(const host::entry&)>*>(user);
  host::entry x;
  x.path = e->path_utf8 ? e->path_utf8 : "";
  x.size = e->size;
  x.mtime = e->mtime_unix;
  x.cloud_only = (e->flags & MV_ADDON_FILE_CLOUD_ONLY) != 0;
  return (*fn)(x) ? 1 : 0;
}

// A pixel call with the grow-and-retry buffer rule (mediaviewer_addon.h v2).
template <typename Call>
result<rgb_frame> pixels(Call&& call) {
  rgb_frame f;
  f.rgb.resize(512u * 512u * 3u);
  for (int attempt = 0; attempt < 2; ++attempt) {
    uint32_t w = 0, h = 0;
    const mv_status s = call(f.rgb.data(), static_cast<uint64_t>(f.rgb.size()), &w, &h);
    if (s == MV_OK) {
      f.width = w;
      f.height = h;
      f.rgb.resize(static_cast<std::size_t>(w) * h * 3);
      return f;
    }
    if (s != MV_ERR_INVALID_ARG || w == 0 || h == 0) return err(to_status(s));
    f.rgb.resize(static_cast<std::size_t>(w) * h * 3);
  }
  return err(status::internal);
}

result<std::string> path_out(mv_status (*fill)(char*, uint32_t, void*), void* ctx) {
  std::string buf(4096, '\0');
  const mv_status s = fill(buf.data(), static_cast<uint32_t>(buf.size()), ctx);
  if (s != MV_OK) return err(to_status(s));
  buf.resize(std::strlen(buf.c_str()));
  return buf;
}

}  // namespace

bool host::has_pixels() const noexcept {
  return api_ && api_->host_api >= 2 &&
         api_->struct_size >= offsetof(mv_host_api, piece_dir) + sizeof(api_->piece_dir) &&
         api_->decode_still_rgb && api_->sampler_open;
}

bool host::has_tag_facts() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, tag_facts) + sizeof(api_->tag_facts) &&
         api_->tag_facts;
}

result<mv_addon_tag_facts> host::tag_facts(const std::string& path) const {
  if (!has_tag_facts()) return err(status::unsupported_format);
  mv_addon_tag_facts out{};
  out.struct_size = sizeof(out);
  const mv_status s = api_->tag_facts(api_->host, path.c_str(), &out);
  if (s != MV_OK) return err(to_status(s));
  return out;
}

bool host::has_route_of() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, route_of) + sizeof(api_->route_of) && api_->route_of;
}

result<std::vector<mv_addon_route_point>> host::route_of(const std::string& path, std::uint32_t max_points) const {
  if (!has_route_of()) return err(status::unsupported_format);
  std::vector<mv_addon_route_point> out(max_points);
  std::uint32_t n = 0;
  const mv_status s = api_->route_of(api_->host, path.c_str(), out.data(), max_points, &n);
  if (s != MV_OK) return err(to_status(s));
  out.resize(std::min(n, max_points));
  return out;
}

bool host::has_cues() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, read_cues) + sizeof(api_->read_cues) && api_->read_cues;
}

namespace {
int32_t MV_CALL cue_thunk(void* user, const mv_addon_cue* c) {
  const auto& visit = *static_cast<const std::function<bool(const host::cue&)>*>(user);
  if (!c || !c->text_utf8) return 1;
  host::cue out;
  out.kind = c->kind;
  out.start_ms = c->start_ms;
  out.end_ms = c->end_ms;
  out.text = c->text_utf8;
  return visit(out) ? 1 : 0;
}
}  // namespace

expected host::read_cues(const std::string& path, std::int64_t start_ms, std::int64_t max_ms, std::uint32_t max_cues,
                         const std::function<bool(const cue&)>& visit) const {
  if (!has_cues()) return err(status::unsupported_format);
  void* user = const_cast<void*>(static_cast<const void*>(&visit));
  const mv_status s = api_->read_cues(api_->host, path.c_str(), start_ms, max_ms, max_cues, &cue_thunk, user);
  return s == MV_OK ? expected{} : err(to_status(s));
}

namespace {
struct place_visit {
  const std::function<bool()>* keep_going;
  std::vector<std::string> paths;
};
int32_t MV_CALL place_thunk(void* user, const char* path) {
  auto& v = *static_cast<place_visit*>(user);
  if (!path) return (*v.keep_going)() ? 1 : 0;
  v.paths.emplace_back(path);
  return 1;
}
}  // namespace

result<std::vector<std::string>> host::place_matches(const std::string& place,
                                                     const std::function<bool()>& keep_going) const {
  if (!api_ || api_->struct_size < offsetof(mv_host_api, place_matches) + sizeof(api_->place_matches) ||
      !api_->place_matches) {
    return err(status::not_found);
  }
  place_visit v{&keep_going, {}};
  const mv_status s = api_->place_matches(api_->host, place.c_str(), &place_thunk, &v);
  if (s != MV_OK) return err(to_status(s));
  return std::move(v.paths);
}

bool host::has_jpeg_shrink() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, jpeg_shrink) + sizeof(api_->jpeg_shrink) &&
         api_->jpeg_shrink;
}

result<std::vector<std::uint8_t>> host::jpeg_shrink(std::span<const std::uint8_t> jpeg, std::uint32_t max_edge,
                                                    std::uint32_t quality) const {
  if (!has_jpeg_shrink()) return err(status::unsupported_format);
  std::vector<std::uint8_t> out(8u * 1024u);  // a 64 px tile is 1.5 to 2 KB
  for (int attempt = 0; attempt < 2; ++attempt) {
    uint64_t n = 0;
    const mv_status s = api_->jpeg_shrink(api_->host, jpeg.data(), static_cast<uint64_t>(jpeg.size()), max_edge, quality,
                                          out.data(), static_cast<uint64_t>(out.size()), &n);
    if (s == MV_OK) {
      out.resize(static_cast<std::size_t>(n));
      return out;
    }
    if (s != MV_ERR_INVALID_ARG || n <= out.size() || n > (4u << 20)) return err(to_status(s));
    out.resize(static_cast<std::size_t>(n));
  }
  return err(status::internal);
}

bool host::has_face_hints() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, face_hints) + sizeof(api_->face_hints) && api_->face_hints;
}

result<std::vector<mv_addon_face_hint>> host::face_hints(const std::string& path) const {
  if (!has_face_hints()) return err(status::unsupported_format);
  std::vector<mv_addon_face_hint> out(32);
  uint32_t n = 0;
  const mv_status s = api_->face_hints(api_->host, path.c_str(), out.data(), static_cast<uint32_t>(out.size()), &n);
  if (s != MV_OK) return err(to_status(s));
  out.resize(std::min<std::size_t>(n, out.size()));
  return out;
}

bool host::has_trash() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, put_back_item) + sizeof(api_->put_back_item) &&
         api_->trash_item && api_->put_back_item;
}

result<host::trashed> host::trash_item(const std::string& key) const {
  if (!has_trash()) return err(status::unsupported_format);
  std::string at(4096, '\0');
  uint32_t refused = 0, size = 0;
  const mv_status s = api_->trash_item(api_->host, key.c_str(), &refused, at.data(), static_cast<uint32_t>(at.size()),
                                       &size);
  // MV_ERR_INVALID_ARG with a larger size: binned, but where is longer than
  // any path; it goes on without a Put back rather than binning twice.
  if (s == MV_ERR_INVALID_ARG && size > at.size()) return trashed{refused != 0, {}};
  if (s != MV_OK) return err(to_status(s));
  at.resize(size > 0 ? size - 1 : 0);
  return trashed{refused != 0, std::move(at)};
}

result<bool> host::put_back_item(const std::string& key, const std::string& at) const {
  if (!has_trash()) return err(status::unsupported_format);
  uint32_t taken = 0;
  const mv_status s = api_->put_back_item(api_->host, key.c_str(), at.c_str(), &taken);
  if (s != MV_OK) return err(to_status(s));
  return taken == 0;
}

expected host::note_deleted_photos(const std::vector<std::string>& keys, bool withdraw) const {
  if (!api_ || api_->struct_size < offsetof(mv_host_api, note_deleted_photos) + sizeof(api_->note_deleted_photos) ||
      !api_->note_deleted_photos) {
    return err(status::unsupported_format);
  }
  std::vector<const char*> ptrs;
  ptrs.reserve(keys.size());
  for (const std::string& k : keys) ptrs.push_back(k.c_str());
  const mv_status s = api_->note_deleted_photos(api_->host, ptrs.data(), static_cast<uint32_t>(ptrs.size()),
                                                       withdraw ? 1u : 0u);
  if (s != MV_OK) return err(to_status(s));
  return {};
}

bool host::has_jpeg_sensitive_blur() const noexcept {
  return api_ &&
         api_->struct_size >= offsetof(mv_host_api, jpeg_sensitive_blur) + sizeof(api_->jpeg_sensitive_blur) &&
         api_->jpeg_sensitive_blur;
}

result<std::vector<std::uint8_t>> host::jpeg_sensitive_blur(std::span<const std::uint8_t> jpeg) const {
  if (!has_jpeg_sensitive_blur()) return err(status::unsupported_format);
  std::vector<std::uint8_t> out(64u * 1024u);
  for (int attempt = 0; attempt < 2; ++attempt) {
    uint64_t n = 0;
    const mv_status s = api_->jpeg_sensitive_blur(api_->host, jpeg.data(), static_cast<uint64_t>(jpeg.size()), out.data(),
                                                  static_cast<uint64_t>(out.size()), &n);
    if (s == MV_OK) {
      out.resize(static_cast<std::size_t>(n));
      return out;
    }
    if (s != MV_ERR_INVALID_ARG || n <= out.size() || n > (8u << 20)) return err(to_status(s));
    out.resize(static_cast<std::size_t>(n));
  }
  return err(status::internal);
}

bool host::has_jpeg_face_crop() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, jpeg_face_crop) + sizeof(api_->jpeg_face_crop) &&
         api_->jpeg_face_crop;
}

result<std::vector<std::uint8_t>> host::jpeg_face_crop(std::span<const std::uint8_t> jpeg, const std::array<float, 4>& box,
                                                       std::uint32_t max_edge, std::uint32_t quality) const {
  if (!has_jpeg_face_crop()) return err(status::unsupported_format);
  std::vector<std::uint8_t> out(32u * 1024u);
  for (int attempt = 0; attempt < 2; ++attempt) {
    uint64_t n = 0;
    const mv_status s = api_->jpeg_face_crop(api_->host, jpeg.data(), static_cast<uint64_t>(jpeg.size()), box.data(),
                                             max_edge, quality, out.data(), static_cast<uint64_t>(out.size()), &n);
    if (s == MV_OK) {
      out.resize(static_cast<std::size_t>(n));
      return out;
    }
    if (s != MV_ERR_INVALID_ARG || n <= out.size() || n > (4u << 20)) return err(to_status(s));
    out.resize(static_cast<std::size_t>(n));
  }
  return err(status::internal);
}

bool host::has_thumbnail_make() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, thumbnail_make) + sizeof(api_->thumbnail_make) &&
         api_->thumbnail_make;
}

result<std::vector<std::uint8_t>> host::thumbnail_make(const std::string& path, std::int64_t pts_ms) const {
  if (!has_thumbnail_make()) return err(status::unsupported_format);
  std::vector<std::uint8_t> out(96u * 1024u);
  for (int attempt = 0; attempt < 2; ++attempt) {
    uint64_t n = 0;
    const mv_status s = api_->thumbnail_make(api_->host, path.c_str(), pts_ms, out.data(),
                                             static_cast<uint64_t>(out.size()), &n);
    if (s == MV_OK) {
      out.resize(static_cast<std::size_t>(n));
      return out;
    }
    if (s != MV_ERR_INVALID_ARG || n <= out.size() || n > (8u << 20)) return err(to_status(s));
    out.resize(static_cast<std::size_t>(n));
  }
  return err(status::internal);
}

namespace {
int32_t MV_CALL label_thunk(void* user, uint32_t index, const char* label) {
  auto& out = *static_cast<std::vector<std::string>*>(user);
  if (index < out.size() && label) out[index] = label;
  return 1;
}
}  // namespace

result<std::string> host::addon_request(const char* addon_id, const char* method, const std::string& json) const {
  if (!api_ || api_->struct_size < offsetof(mv_host_api, addon_request) + sizeof(api_->addon_request) ||
      !api_->addon_request) {
    return err(status::not_found);
  }
  std::string out;
  const auto keep = [](void* user, const char* text) { *static_cast<std::string*>(user) = text ? text : ""; };
  const mv_status s = api_->addon_request(api_->host, addon_id, method, json.c_str(), keep, &out);
  if (s != MV_OK) return err(to_status(s));
  return out;
}

result<std::vector<std::string>> host::place_labels(std::span<const mv_addon_route_point> points) const {
  if (!api_ || api_->struct_size < offsetof(mv_host_api, place_labels) + sizeof(api_->place_labels) ||
      !api_->place_labels) {
    return err(status::not_found);
  }
  std::vector<std::string> out(points.size());
  const mv_status s =
      api_->place_labels(api_->host, points.data(), static_cast<uint32_t>(points.size()), &label_thunk, &out);
  if (s != MV_OK) return err(to_status(s));
  return out;
}

bool host::has_document_text() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, document_text) + sizeof(api_->document_text) &&
         api_->document_text;
}

namespace {
int32_t MV_CALL doc_text_thunk(void* user, const mv_addon_doc_text* t) {
  const auto& visit = *static_cast<const std::function<bool(const host::doc_line&)>*>(user);
  if (!t || !t->text_utf8) return 1;
  host::doc_line out;
  out.page = t->page;
  out.page_count = t->page_count;
  out.text = t->text_utf8;
  return visit(out) ? 1 : 0;
}
}  // namespace

expected host::document_text(const std::string& path, const std::function<bool(const doc_line&)>& visit) const {
  if (!has_document_text()) return err(status::unsupported_format);
  void* user = const_cast<void*>(static_cast<const void*>(&visit));
  const mv_status s = api_->document_text(api_->host, path.c_str(), &doc_text_thunk, user);
  return s == MV_OK ? expected{} : err(to_status(s));
}

bool host::has_walk2() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, walk_files2) + sizeof(api_->walk_files2) &&
         api_->walk_files2;
}

expected host::walk(const std::string& root, int max_depth,
                    const std::function<bool(const entry&)>& visit) const {
  void* user = const_cast<void*>(static_cast<const void*>(&visit));
  // An older host has no walk_files2: its walk leaves cloud-only files out
  // (or, before 2026-10-05, every OneDrive file), which is what it was.
  const mv_status s = has_walk2() ? api_->walk_files2(api_->host, root.c_str(), max_depth, &walk2_thunk, user)
                                  : api_->walk_files(api_->host, root.c_str(), max_depth, &walk_thunk, user);
  return s == MV_OK ? expected{} : err(to_status(s));
}

bool host::has_watch_tree() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, watch_tree) + sizeof(api_->watch_tree) &&
         api_->watch_tree;
}

result<std::vector<bool>> host::watch_tree(const std::vector<std::string>& roots, tree_change_fn on_change,
                                           void* user) const {
  if (!has_watch_tree()) return err(status::unsupported_format);
  std::vector<const char*> raw;
  raw.reserve(roots.size());
  for (const std::string& r : roots) raw.push_back(r.c_str());
  std::vector<std::uint8_t> ok(roots.size(), 0);
  const mv_status s = api_->watch_tree(api_->host, raw.data(), static_cast<std::uint32_t>(raw.size()),
                                       roots.empty() ? nullptr : on_change, user, ok.data());
  if (s != MV_OK) return err(to_status(s));
  return std::vector<bool>(ok.begin(), ok.end());
}

result<host::stat_result> host::stat(const std::string& path) const {
  stat_result r;
  uint32_t dir = 0;
  const mv_status s = api_->stat_file(api_->host, path.c_str(), &r.size, &r.mtime, &dir);
  if (s != MV_OK) return err(to_status(s));
  r.is_directory = dir != 0;
  return r;
}

result<mv_addon_volume> host::volume_of(const std::string& path) const {
  mv_addon_volume v{};
  const mv_status s = api_->volume_of(api_->host, path.c_str(), &v);
  if (s != MV_OK) return err(to_status(s));
  return v;
}

expected host::copy_verified(const std::string& from, const std::string& to,
                             const std::function<bool()>& cancelled) const {
  const char* target = to.c_str();
  mv_addon_copy_request req{};
  req.source_utf8 = from.c_str();
  req.targets_utf8 = &target;
  req.target_count = 1;
  req.read_back = 1;
  req.retries = 1;
  req.user = const_cast<void*>(static_cast<const void*>(&cancelled));
  req.is_cancelled = [](void* user) -> int32_t { return (*static_cast<const std::function<bool()>*>(user))() ? 1 : 0; };
  mv_addon_copy_result out{};
  const mv_status s = api_->copy_verified(api_->host, &req, &out);
  if (s != MV_OK) return err(to_status(s));
  if (out.outcome[0] == MV_COPY_CANCELLED) return err(status::cancelled);
  return out.outcome[0] == MV_COPY_VERIFIED ? expected{} : err(status::io);
}

expected host::make_directories(const std::string& dir) const {
  const mv_status s = api_->make_directories(api_->host, dir.c_str());
  return s == MV_OK ? expected{} : err(to_status(s));
}

expected host::remove_file(const std::string& path) const {
  const mv_status s = api_->remove_file(api_->host, path.c_str());
  return s == MV_OK ? expected{} : err(to_status(s));
}

result<rgb_frame> host::decode_still(const std::string& path, std::uint32_t max_edge) const {
  if (!has_pixels()) return err(status::unsupported_format);
  return pixels([&](uint8_t* out, uint64_t cap, uint32_t* w, uint32_t* h) {
    return api_->decode_still_rgb(api_->host, path.c_str(), max_edge, out, cap, w, h);
  });
}

result<rgb_frame> host::video_frame(const std::string& path, std::int64_t pts_ms,
                                    std::uint32_t max_edge) const {
  if (!has_pixels()) return err(status::unsupported_format);
  auto f = pixels([&](uint8_t* out, uint64_t cap, uint32_t* w, uint32_t* h) {
    return api_->video_frame_rgb(api_->host, path.c_str(), pts_ms, max_edge, out, cap, w, h);
  });
  if (f) f->pts_ms = pts_ms;
  return f;
}

host::sampler::~sampler() {
  if (handle_) api_->sampler_close(api_->host, handle_);
}

result<rgb_frame> host::sampler::next() {
  if (buf_.empty()) buf_.resize(512u * 512u * 3u);
  for (int attempt = 0; attempt < 2; ++attempt) {
    mv_addon_sampled_frame f{};
    const mv_status s = api_->sampler_next(api_->host, handle_, buf_.data(),
                                           static_cast<uint64_t>(buf_.size()), &f);
    if (s == MV_OK) {
      rgb_frame out;
      out.flags = f.flags;
      out.pts_ms = f.pts_ms;
      out.pts_tb = f.pts_tb;
      out.tb_num = f.tb_num;
      out.tb_den = f.tb_den;
      if (!(f.flags & MV_ADDON_FRAME_END)) {
        out.width = f.width;
        out.height = f.height;
        out.rgb.assign(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(
                                                        static_cast<std::size_t>(f.width) * f.height * 3));
      }
      return out;
    }
    if (s != MV_ERR_INVALID_ARG || f.width == 0 || f.height == 0) return err(to_status(s));
    buf_.resize(static_cast<std::size_t>(f.width) * f.height * 3);  // the host kept the frame
  }
  return err(status::internal);
}

result<std::unique_ptr<host::sampler>> host::open_sampler(
    const std::string& path, const mv_addon_sampler_options& options) const {
  if (!has_pixels()) return err(status::unsupported_format);
  void* handle = nullptr;
  mv_addon_video_info info{};
  const mv_status s = api_->sampler_open(api_->host, path.c_str(), &options, &info, &handle);
  if (s != MV_OK) return err(to_status(s));
  return std::unique_ptr<sampler>(new sampler(api_, handle, info));
}

result<std::string> host::thumbnail(const std::string& path) const {
  struct ctx_t {
    const mv_host_api* api;
    const std::string* path;
  } ctx{api_, &path};
  return path_out(
      [](char* out, uint32_t cap, void* c) {
        auto* x = static_cast<ctx_t*>(c);
        return x->api->thumbnail_path(x->api->host, x->path->c_str(), out, cap);
      },
      &ctx);
}

result<std::string> host::moment_thumbnail(const std::string& path, std::int64_t pts_ms,
                                           const rgb_frame* frame) const {
  if (!has_pixels()) return err(status::unsupported_format);
  struct ctx_t {
    const mv_host_api* api;
    const std::string* path;
    std::int64_t ms;
    const rgb_frame* frame;
  } ctx{api_, &path, pts_ms, frame};
  return path_out(
      [](char* out, uint32_t cap, void* c) {
        auto* x = static_cast<ctx_t*>(c);
        return x->api->moment_thumbnail(x->api->host, x->path->c_str(), x->ms,
                                        x->frame ? x->frame->rgb.data() : nullptr,
                                        x->frame ? x->frame->width : 0,
                                        x->frame ? x->frame->height : 0, out, cap);
      },
      &ctx);
}

result<std::string> host::piece_dir(const std::string& piece) const {
  if (!has_pixels()) return err(status::io);
  struct ctx_t {
    const mv_host_api* api;
    const std::string* piece;
  } ctx{api_, &piece};
  return path_out(
      [](char* out, uint32_t cap, void* c) {
        auto* x = static_cast<ctx_t*>(c);
        return x->api->piece_dir(x->api->host, x->piece->c_str(), out, cap);
      },
      &ctx);
}

bool host::has_thumbnail_bytes() const noexcept {
  return api_ && api_->struct_size >= offsetof(mv_host_api, thumbnail_store_jpeg) +
                                          sizeof(api_->thumbnail_store_jpeg) &&
         api_->thumbnail_jpeg && api_->thumbnail_store_jpeg;
}

result<std::vector<std::uint8_t>> host::thumbnail_jpeg(const std::string& path,
                                                       std::int64_t pts_ms) const {
  if (!has_thumbnail_bytes()) return err(status::unsupported_format);
  std::vector<std::uint8_t> buf(96u * 1024u);
  for (int attempt = 0; attempt < 2; ++attempt) {
    uint64_t n = 0;
    const mv_status s = api_->thumbnail_jpeg(api_->host, path.c_str(), pts_ms, buf.data(),
                                             static_cast<uint64_t>(buf.size()), &n);
    if (s == MV_OK) {
      buf.resize(static_cast<std::size_t>(n));
      return buf;
    }
    if (s != MV_ERR_INVALID_ARG || n <= buf.size() || n > (8u << 20)) return err(to_status(s));
    buf.resize(static_cast<std::size_t>(n));
  }
  return err(status::internal);
}

expected host::store_thumbnail_jpeg(const std::string& path, std::int64_t pts_ms,
                                    std::span<const std::uint8_t> jpeg) const {
  if (!has_thumbnail_bytes()) return err(status::unsupported_format);
  const mv_status s = api_->thumbnail_store_jpeg(api_->host, path.c_str(), pts_ms, jpeg.data(),
                                                 static_cast<uint64_t>(jpeg.size()));
  return s == MV_OK ? expected{} : err(to_status(s));
}

bool host::should_yield() const noexcept {
  return api_->should_yield && api_->should_yield(api_->host) != 0;
}

void host::post(mv_addon_event_kind kind, mv_status st, std::uint64_t id,
                std::int64_t payload) const noexcept {
  if (!api_->post_event) return;
  mv_addon_event e{};
  e.kind = static_cast<uint32_t>(kind);
  e.status = static_cast<uint32_t>(st);
  e.id = id;
  e.payload = payload;
  api_->post_event(api_->host, &e);
}

result<std::string> host::data_dir() const {
  struct ctx_t {
    const mv_host_api* api;
  } ctx{api_};
  return path_out(
      [](char* out, uint32_t cap, void* c) {
        auto* x = static_cast<ctx_t*>(c);
        return x->api->data_dir(x->api->host, out, cap);
      },
      &ctx);
}

}  // namespace mv::ai
