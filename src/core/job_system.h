// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The MPMC job queue and its worker pool.
//
// docs/design/02-architecture.md: one MPMC job queue, N = cores-2 workers, and
// "Every job carries a generation counter tied to the current view intent.
// Navigating away bumps the generation; in-flight decodes check it at tile
// boundaries and abandon."
//
// The generation counter exists in PR 1, before there is anything to cancel,
// because retrofitting cancellation into a decode path that never expected it
// is how fast arrow-key scrubbing ends up queueing 200 dead decodes.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

#include "core/status.h"

namespace mv {

using job_id = std::uint64_t;
using generation = std::uint32_t;

inline constexpr job_id invalid_job = 0;

// Generation 0 is not a view intent: queued work is not abandoned when the
// user arrows to the next photo. Thumb jobs use it (PR 4). Background jobs run
// on at most worker_count - 1 workers at once (all of one), so the view's
// next job never waits for a sweep job to finish (issue #160).
inline constexpr generation background_generation = 0;

// Handed to every running job. The job checks `cancelled()` at whatever
// granularity it can abandon at — a tile boundary, a scanline block, a packet.
class job_context {
 public:
  job_context(job_id id, generation gen, const std::atomic<generation>* current,
              std::uint32_t worker) noexcept
      : id_(id), gen_(gen), current_(current), worker_(worker) {}

  [[nodiscard]] job_id id() const noexcept { return id_; }
  [[nodiscard]] generation gen() const noexcept {
    return handoff_ ? handoff_->load(std::memory_order_acquire) : gen_;
  }
  [[nodiscard]] std::uint32_t worker_index() const noexcept { return worker_; }

  // True once the view intent this job was submitted for has moved on.
  // Background jobs (generation 0) are not view-tied.
  [[nodiscard]] bool cancelled() const noexcept {
    const generation mine = gen();
    if (mine == background_generation) return false;
    return current_->load(std::memory_order_relaxed) != mine;
  }

  // A copy whose generation is read from `handoff` (which starts at gen()).
  // Storing a newer generation there hands a running job to that view intent
  // instead of abandoning it: the ABI does this when the user lands on a
  // neighbour whose prefetch decode is already under way, which the
  // navigation would otherwise cancel and start again from nothing.
  // `handoff` must outlive the job.
  [[nodiscard]] job_context handed_off_via(const std::atomic<generation>* handoff) const noexcept {
    job_context copy = *this;
    copy.handoff_ = handoff;
    return copy;
  }

 private:
  job_id id_;
  generation gen_;
  const std::atomic<generation>* current_;
  std::uint32_t worker_;
  const std::atomic<generation>* handoff_ = nullptr;
};

// A job body. Runs on a pool thread; must never touch the D3D11 immediate
// context and must never block on the UI or render thread.
// Exceptions become out_of_memory (bad_alloc) or internal completions.
using job_fn = std::function<status(const job_context&)>;

// Called on the pool thread when a job finishes, including when it was
// cancelled before it ran. This is where the ABI layer pushes a completion
// record — it does NOT marshal to a dispatcher (docs/design/14-abi.md).
// Must not throw. Violations are logged and contained; callbacks are not retried.
using job_done_fn = std::function<void(job_id, generation, status)>;

class job_system {
 public:
  // Both are defined out of line: `impl` is incomplete here, so an inline
  // constructor would need unique_ptr<impl>'s deleter at every call site.
  job_system() noexcept;
  ~job_system();

  job_system(const job_system&) = delete;
  job_system& operator=(const job_system&) = delete;

  // worker_count == 0 selects max(1, hardware_concurrency - 2): the UI thread
  // and the render thread are not the pool's to spend.
  [[nodiscard]] status start(std::uint32_t worker_count = 0) noexcept;

  // Drains the queue of not-yet-started jobs (reporting them cancelled), then
  // joins. Safe to call twice.
  void shutdown() noexcept;

  [[nodiscard]] std::uint32_t worker_count() const noexcept { return worker_count_; }

  // [any-thread] Submits at the current generation. Returns invalid_job if the
  // pool is not running.
  job_id submit(job_fn fn, job_done_fn on_done = {}) noexcept;

  // [any-thread] Submits explicitly at `gen`, for a caller that captured the
  // generation before doing preparatory work.
  job_id submit_at(generation gen, job_fn fn, job_done_fn on_done = {}) noexcept;

  // [any-thread] As submit_at, but at the front of its lane: it runs before
  // everything already queued there. For work the user is waiting on now
  // inside a long sweep, such as the thumbnails of the tiles on screen ahead
  // of the folder's backfill (docs/design/04, "Thumbnails / filmstrip"). Of
  // several, the last one submitted runs first.
  job_id submit_front(generation gen, job_fn fn, job_done_fn on_done = {}) noexcept;

  // [any-thread, no-block] Bumps the view generation. Everything queued or
  // running at the old generation is abandoned at its next check.
  generation bump_generation() noexcept;

  [[nodiscard]] generation current_generation() const noexcept {
    return generation_.load(std::memory_order_relaxed);
  }

  // Diagnostics for the F3 overlay. Approximate by construction.
  [[nodiscard]] std::uint64_t submitted() const noexcept {
    return submitted_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t completed() const noexcept {
    return completed_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t cancelled() const noexcept {
    return cancelled_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::size_t queue_depth() const noexcept;

  // [any-thread, no-block] View-tied (non-background) jobs waiting for a
  // worker, and running. A background pass that must never compete with the
  // view (#291's folder tag pass) steps aside while either is non-zero:
  // queued work gets its worker back at once (the pass re-queues itself),
  // running work is waited out. Approximate by construction, like the
  // counters above.
  [[nodiscard]] std::uint32_t foreground_queued() const noexcept {
    return fg_queued_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint32_t foreground_running() const noexcept {
    return fg_running_.load(std::memory_order_relaxed);
  }

 private:
  struct impl;
  std::unique_ptr<impl> impl_;

  std::atomic<generation> generation_{1};
  std::atomic<job_id> next_id_{1};
  std::atomic<std::uint64_t> submitted_{0};
  std::atomic<std::uint64_t> completed_{0};
  std::atomic<std::uint64_t> cancelled_{0};
  std::uint32_t worker_count_{0};
  std::atomic<std::uint32_t> fg_queued_{0};
  std::atomic<std::uint32_t> fg_running_{0};

  job_id enqueue(generation gen, job_fn fn, job_done_fn on_done, bool front) noexcept;
};

}  // namespace mv
