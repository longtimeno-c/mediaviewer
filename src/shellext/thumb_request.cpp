// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shellext/thumb_request.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <utility>

#include "codec/format.h"
#include "image/sensitive_blur.h"
#include "image/thumb.h"
#include "shellext/thumb_runner.h"

namespace mv::shellext {
namespace {

// What the waiting caller and the decode thread share. The thread holds a
// reference past the caller's deadline, so it outlives an abandoned request.
struct pending {
  std::mutex mu;
  std::condition_variable done_cv;
  bool done = false;
  bool woken = false;  // the decode handed work back (caller_service)
  std::optional<result<bgra_thumb>> answer;
  std::atomic<generation> current{1};  // bumped to cancel
  std::unique_ptr<detail::thumb_work> work;
};

// Decode threads running, abandoned ones included. Atomic for
// decodes_in_flight(); changed only under g_slot_mu, so a request waiting for
// a slot hears when one frees.
std::atomic<std::uint32_t> g_in_flight{0};
std::mutex g_slot_mu;
std::condition_variable g_slot_cv;

// Explorer asks for several thumbnails at once. A request over the cap used
// to be refused on the spot, and Explorer keeps a refusal: the tile showed the
// file-type icon until the cache was cleared. Now it waits, within its own
// deadline, for one of the others to finish.
bool take_slot(std::chrono::steady_clock::time_point end) {
  std::unique_lock lock(g_slot_mu);
  if (!g_slot_cv.wait_until(lock, end, [] { return g_in_flight.load(std::memory_order_acquire) < kMaxInFlight; })) {
    return false;
  }
  g_in_flight.fetch_add(1, std::memory_order_acq_rel);
  return true;
}

void give_slot() noexcept {
  std::lock_guard lock(g_slot_mu);
  g_in_flight.fetch_sub(1, std::memory_order_acq_rel);
  g_slot_cv.notify_one();
}

// A still: the bytes, read whole by the host under kMaxSourceBytes.
class still_work final : public detail::thumb_work {
 public:
  still_work(std::vector<std::uint8_t>&& bytes, std::uint32_t cx) noexcept
      : bytes_(std::move(bytes)), cx_(cx) {}
  result<bgra_thumb> run(const job_context& ctx) override {
    return render_thumbnail(bytes_, cx_, &ctx);
  }

 private:
  std::vector<std::uint8_t> bytes_;
  std::uint32_t cx_;
};

}  // namespace

namespace detail {

bgra_thumb to_bgra(std::uint32_t width, std::uint32_t height,
                   std::vector<std::uint8_t>&& rgba) noexcept {
  bgra_thumb out;
  out.width = width;
  out.height = height;
  out.bgra = std::move(rgba);
  std::uint8_t* p = out.bgra.data();
  const std::size_t n = static_cast<std::size_t>(out.width) * out.height;
  for (std::size_t i = 0; i < n; ++i, p += 4) {
    const std::uint32_t a = p[3];
    std::swap(p[0], p[2]);
    if (a == 255) continue;
    out.has_alpha = true;
    p[0] = static_cast<std::uint8_t>((p[0] * a + 127) / 255);
    p[1] = static_cast<std::uint8_t>((p[1] * a + 127) / 255);
    p[2] = static_cast<std::uint8_t>((p[2] * a + 127) / 255);
  }
  return out;
}

result<bgra_thumb> run_bounded(std::unique_ptr<thumb_work> work,
                               std::chrono::milliseconds deadline,
                               caller_service* service) noexcept {
  if (!work) return err(status::invalid_arg);
  const auto end = std::chrono::steady_clock::now() + deadline;
  // Reserve a slot before starting the thread; the thread gives it back as
  // the last thing it does, after it has released everything it holds.
  try {
    if (!take_slot(end)) {
      if (service) service->close();
      return err(status::busy);  // refused, not abandoned: nothing of ours is running
    }
  } catch (...) {  // std::system_error from the mutex: no slot was taken
    if (service) service->close();
    return err(status::internal);
  }
  std::shared_ptr<pending> job;
  try {
    job = std::make_shared<pending>();
    job->work = std::move(work);
    if (service) {
      // Weak: the work (which may hold what calls this) is owned by `job`.
      service->bind([weak = std::weak_ptr<pending>(job)] {
        if (auto j = weak.lock()) {
          std::lock_guard lock(j->mu);
          j->woken = true;
          j->done_cv.notify_all();
        }
      });
    }
    std::thread([job]() mutable {
      result<bgra_thumb> r = err(status::internal);
      try {
        const job_context ctx(0, 1, &job->current, 0);
        r = job->work->run(ctx);
      } catch (const std::bad_alloc&) {
        r = err(status::out_of_memory);
      } catch (...) {
        r = err(status::internal);
      }
      job->work.reset();  // the bytes, or the stream and FFmpeg's contexts
      {
        std::lock_guard lock(job->mu);
        job->answer.emplace(std::move(r));
        job->done = true;
        job->done_cv.notify_all();
      }
      job.reset();
      give_slot();
    }).detach();
  } catch (const std::bad_alloc&) {
    give_slot();
    if (service) service->close();
    return err(status::out_of_memory);
  } catch (...) {
    give_slot();
    if (service) service->close();
    return err(status::internal);  // no thread could be started
  }
  std::unique_lock lock(job->mu);
  for (;;) {
    if (!job->done_cv.wait_until(lock, end, [&] { return job->done || job->woken; })) {
      job->current.store(2, std::memory_order_relaxed);  // tell the decode to stop
      lock.unlock();
      if (service) service->close();  // and fail the reads it is waiting on
      return err(status::cancelled);
    }
    if (job->done) break;
    job->woken = false;
    lock.unlock();
    service->serve();  // only a service wakes this thread
    lock.lock();
  }
  result<bgra_thumb> answer = std::move(*job->answer);
  lock.unlock();
  if (service) service->close();
  return answer;
}

}  // namespace detail

void blur_sensitive(bgra_thumb& t) noexcept {
  if (t.width == 0 || t.height == 0 || t.bgra.size() < static_cast<std::size_t>(t.width) * t.height * 4u) return;
  image::thumb_pixels p;
  p.width = t.width;
  p.height = t.height;
  p.rgba = std::move(t.bgra);  // channel order does not matter to a box blur
  image::blur_sensitive(p);  // alpha too, so premultiplied stays premultiplied
  t.bgra = std::move(p.rgba);
  if (!t.has_alpha) return;
  // Rounding may leave a colour a step over its alpha: not in a premultiplied DIB.
  std::uint8_t* q = t.bgra.data();
  const std::size_t n = static_cast<std::size_t>(t.width) * t.height;
  for (std::size_t i = 0; i < n; ++i, q += 4) {
    q[0] = std::min(q[0], q[3]);
    q[1] = std::min(q[1], q[3]);
    q[2] = std::min(q[2], q[3]);
  }
}

std::uint32_t decodes_in_flight() noexcept { return g_in_flight.load(std::memory_order_acquire); }

source_kind classify(std::span<const std::uint8_t> head) noexcept {
  return codec::probe(head) == codec::format_family::unknown ? source_kind::clip
                                                             : source_kind::still;
}

result<bgra_thumb> render_thumbnail(std::span<const std::uint8_t> bytes, std::uint32_t cx,
                                    const job_context* ctx) {
  if (bytes.empty() || bytes.size() > kMaxSourceBytes) return err(status::invalid_arg);
  const std::uint32_t edge = std::clamp<std::uint32_t>(cx, 16, kMaxThumbEdge);
  MV_TRY(image::thumb_pixels t, image::make_thumb_rgba(bytes, edge, ctx));
  if (t.width == 0 || t.height == 0 ||
      t.rgba.size() < static_cast<std::size_t>(t.width) * t.height * 4u) {
    return err(status::corrupt);
  }
  if (ctx && ctx->cancelled()) return err(status::cancelled);
  return detail::to_bgra(t.width, t.height, std::move(t.rgba));
}

result<bgra_thumb> render_thumbnail_by(std::vector<std::uint8_t> bytes, std::uint32_t cx,
                                       std::chrono::milliseconds deadline) {
  std::unique_ptr<detail::thumb_work> work;
  try {
    work = std::make_unique<still_work>(std::move(bytes), cx);
  } catch (const std::bad_alloc&) {
    return err(status::out_of_memory);
  }
  return detail::run_bounded(std::move(work), deadline);
}

}  // namespace mv::shellext
