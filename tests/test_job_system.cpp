// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <pthread/qos.h>
#elif defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#endif

#include "core/job_system.h"
#include "core/parallel.h"

using namespace std::chrono_literals;

namespace {

// Waits for a predicate rather than sleeping a fixed amount: a timing-sensitive
// test that sleeps is a test that goes flaky on a busy CI box.
template <typename Predicate>
bool wait_for(Predicate p, std::chrono::milliseconds timeout = 5s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (p()) return true;
    std::this_thread::sleep_for(1ms);
  }
  return p();
}

}  // namespace

TEST_CASE("job_system runs work and reports completion", "[core][jobs]") {
  mv::job_system jobs;
  REQUIRE(jobs.start(2) == mv::status::ok);
  REQUIRE(jobs.worker_count() == 2);

  std::atomic<int> ran{0};
  std::atomic<int> done{0};
  std::atomic<mv::status> reported{mv::status::internal};

  const mv::job_id id = jobs.submit(
      [&](const mv::job_context& ctx) {
        REQUIRE(ctx.id() != mv::invalid_job);
        ran.fetch_add(1);
        return mv::status::ok;
      },
      [&](mv::job_id, mv::generation, mv::status s) {
        reported.store(s);
        done.fetch_add(1);
      });

  REQUIRE(id != mv::invalid_job);
  REQUIRE(wait_for([&] { return done.load() == 1; }));
  REQUIRE(ran.load() == 1);
  REQUIRE(reported.load() == mv::status::ok);
  REQUIRE(jobs.completed() == 1);
}

TEST_CASE("bumping the generation abandons queued work", "[core][jobs][cancellation]") {
  // The scenario this exists for: arrow-keying through a folder queues a decode
  // per file. Without generations, all two hundred run.
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);

  std::atomic<bool> release{false};
  std::atomic<int> bodies_run{0};
  std::atomic<int> completions{0};
  std::atomic<int> cancelled_completions{0};

  // Occupy the single worker so the rest of the batch is still queued when the
  // generation moves.
  jobs.submit([&](const mv::job_context&) {
    while (!release.load(std::memory_order_acquire)) std::this_thread::sleep_for(1ms);
    return mv::status::ok;
  });

  constexpr int queued = 50;
  for (int i = 0; i < queued; ++i) {
    jobs.submit(
        [&](const mv::job_context&) {
          bodies_run.fetch_add(1);
          return mv::status::ok;
        },
        [&](mv::job_id, mv::generation, mv::status s) {
          if (s == mv::status::cancelled) cancelled_completions.fetch_add(1);
          completions.fetch_add(1);
        });
  }

  const mv::generation before = jobs.current_generation();
  const mv::generation after = jobs.bump_generation();
  REQUIRE(after == before + 1);

  release.store(true, std::memory_order_release);
  REQUIRE(wait_for([&] { return completions.load() == queued; }));

  // Every one of them was abandoned before its body ran, and every one still
  // reported a completion — nothing is left waiting on an answer that never
  // comes.
  REQUIRE(bodies_run.load() == 0);
  REQUIRE(cancelled_completions.load() == queued);
  REQUIRE(jobs.cancelled() >= static_cast<std::uint64_t>(queued));
}

TEST_CASE("a running job sees cancellation through its context", "[core][jobs][cancellation]") {
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);

  std::atomic<bool> started{false};
  std::atomic<bool> observed_cancel{false};
  std::atomic<bool> finished{false};

  jobs.submit(
      [&](const mv::job_context& ctx) {
        started.store(true);
        // Stands in for a tile boundary in a decode loop.
        for (int i = 0; i < 100000; ++i) {
          if (ctx.cancelled()) {
            observed_cancel.store(true);
            return mv::status::cancelled;
          }
          std::this_thread::sleep_for(100us);
        }
        return mv::status::ok;
      },
      [&](mv::job_id, mv::generation, mv::status) { finished.store(true); });

  REQUIRE(wait_for([&] { return started.load(); }));
  jobs.bump_generation();
  REQUIRE(wait_for([&] { return finished.load(); }));
  REQUIRE(observed_cancel.load());
}

TEST_CASE("a running job handed the new generation is not cancelled by it",
          "[core][jobs][cancellation]") {
  // The ABI's case: a neighbour's prefetch decode is running when the user
  // arrows onto it. The navigation bumps the generation; handing the job that
  // generation keeps its work instead of cancelling and restarting it.
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);

  const mv::generation submitted = jobs.current_generation();
  std::atomic<mv::generation> handoff{submitted};
  std::atomic<bool> started{false};
  std::atomic<bool> go_on{false};
  std::atomic<bool> cancelled_after_bump{true};
  std::atomic<mv::generation> seen{0};
  std::atomic<mv::status> result{mv::status::internal};

  jobs.submit(
      [&](const mv::job_context& pool_ctx) {
        const mv::job_context ctx = pool_ctx.handed_off_via(&handoff);
        REQUIRE(ctx.gen() == submitted);
        REQUIRE_FALSE(ctx.cancelled());
        started.store(true);
        while (!go_on.load()) std::this_thread::sleep_for(1ms);
        cancelled_after_bump.store(ctx.cancelled());
        seen.store(ctx.gen());
        return ctx.cancelled() ? mv::status::cancelled : mv::status::ok;
      },
      [&](mv::job_id, mv::generation, mv::status s) { result.store(s); });

  REQUIRE(wait_for([&] { return started.load(); }));
  const mv::generation landed = jobs.bump_generation();
  handoff.store(landed);
  go_on.store(true);
  REQUIRE(wait_for([&] { return result.load() != mv::status::internal; }));
  REQUIRE_FALSE(cancelled_after_bump.load());
  REQUIRE(seen.load() == landed);
  REQUIRE(result.load() == mv::status::ok);

  // Without the hand-off the same bump cancels it, as before.
  std::atomic<bool> plain_cancelled{false};
  std::atomic<bool> plain_done{false};
  std::atomic<bool> plain_started{false};
  std::atomic<mv::generation> stale{jobs.current_generation()};
  jobs.submit(
      [&](const mv::job_context& pool_ctx) {
        const mv::job_context ctx = pool_ctx.handed_off_via(&stale);
        plain_started.store(true);
        while (!ctx.cancelled()) std::this_thread::sleep_for(1ms);
        plain_cancelled.store(true);
        return mv::status::cancelled;
      },
      [&](mv::job_id, mv::generation, mv::status) { plain_done.store(true); });
  REQUIRE(wait_for([&] { return plain_started.load(); }));
  jobs.bump_generation();
  REQUIRE(wait_for([&] { return plain_done.load(); }));
  REQUIRE(plain_cancelled.load());
}

TEST_CASE("shutdown reports never-started jobs rather than dropping them",
          "[core][jobs][shutdown]") {
  // A completion that never arrives is a UI element stuck on a spinner
  // forever. Shutdown must answer every submission.
  auto jobs = std::make_unique<mv::job_system>();
  REQUIRE(jobs->start(1) == mv::status::ok);

  std::atomic<bool> release{false};
  std::atomic<int> completions{0};

  jobs->submit([&](const mv::job_context&) {
    while (!release.load(std::memory_order_acquire)) std::this_thread::sleep_for(1ms);
    return mv::status::ok;
  });

  constexpr int queued = 20;
  for (int i = 0; i < queued; ++i) {
    jobs->submit([](const mv::job_context&) { return mv::status::ok; },
                 [&](mv::job_id, mv::generation, mv::status) { completions.fetch_add(1); });
  }

  release.store(true, std::memory_order_release);
  jobs->shutdown();

  REQUIRE(completions.load() == queued);
}

TEST_CASE("submitting after shutdown fails instead of silently vanishing", "[core][jobs]") {
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);
  jobs.shutdown();
  REQUIRE(jobs.submit([](const mv::job_context&) { return mv::status::ok; }) == mv::invalid_job);
}

TEST_CASE("many producers submit concurrently without loss", "[core][jobs]") {
  mv::job_system jobs;
  REQUIRE(jobs.start(4) == mv::status::ok);

  constexpr int producers = 8;
  constexpr int per_producer = 500;
  std::atomic<int> completions{0};

  std::vector<std::thread> threads;
  threads.reserve(producers);
  for (int p = 0; p < producers; ++p) {
    threads.emplace_back([&] {
      for (int i = 0; i < per_producer; ++i) {
        jobs.submit([](const mv::job_context&) { return mv::status::ok; },
                    [&](mv::job_id, mv::generation, mv::status) { completions.fetch_add(1); });
      }
    });
  }
  for (auto& t : threads) t.join();

  REQUIRE(wait_for([&] { return completions.load() == producers * per_producer; }, 30s));
  REQUIRE(jobs.submitted() == producers * per_producer);
}

TEST_CASE("job exceptions complete with errors and the worker survives callbacks", "[core][jobs]") {
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);
  std::atomic<int> internal{0}, oom{0}, done{0};
  jobs.submit([](const mv::job_context&) -> mv::status { throw std::runtime_error("job"); },
              [&](mv::job_id, mv::generation, mv::status s) {
                if (s == mv::status::internal) ++internal;
                throw std::runtime_error("callback");
              });
  jobs.submit([](const mv::job_context&) -> mv::status { throw std::bad_alloc(); },
              [&](mv::job_id, mv::generation, mv::status s) {
                if (s == mv::status::out_of_memory) ++oom;
              });
  jobs.submit([](const mv::job_context&) { return mv::status::ok; },
              [&](mv::job_id, mv::generation, mv::status) { ++done; });
  REQUIRE(wait_for([&] { return done.load() == 1; }));
  REQUIRE(internal.load() == 1);
  REQUIRE(oom.load() == 1);
  REQUIRE(jobs.completed() == 3);
}

TEST_CASE("view-tied work does not queue behind the background sweep",
          "[core][jobs][priority]") {
  // Opening a camera dump queues a thumbnail job per file at
  // background_generation. With one FIFO queue the first arrow press landed
  // behind all of them and the image took a second to appear. Foreground work
  // jumps that queue.
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);

  std::atomic<bool> release{false};
  std::atomic<int> order{0};
  std::atomic<int> view_rank{-1};

  // Occupy the single worker so everything after this queues up behind it.
  jobs.submit_at(mv::background_generation, [&](const mv::job_context&) {
    while (!release.load(std::memory_order_acquire)) std::this_thread::sleep_for(1ms);
    return mv::status::ok;
  });

  constexpr int sweep = 200;
  for (int i = 0; i < sweep; ++i) {
    jobs.submit_at(mv::background_generation, [&](const mv::job_context&) {
      order.fetch_add(1);
      return mv::status::ok;
    });
  }

  // Submitted last; must run first.
  jobs.submit([&](const mv::job_context&) {
    view_rank.store(order.fetch_add(1));
    return mv::status::ok;
  });

  release.store(true, std::memory_order_release);
  REQUIRE(wait_for([&] { return view_rank.load() >= 0; }));
  REQUIRE(view_rank.load() == 0);

  jobs.shutdown();
}

TEST_CASE("submit_front jumps its own lane, last submitted first",
          "[core][jobs][priority]") {
  // The thumbnails of the tiles on screen are asked for after the folder's
  // backfill has queued a job per file; they must not wait behind it
  // (docs/design/04, "Thumbnails / filmstrip").
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);

  std::atomic<bool> started{false};
  std::atomic<bool> release{false};
  std::mutex mutex;
  std::vector<int> ran;

  // Occupy the single worker, and wait until it has the job, so nothing
  // submitted below can overtake it.
  jobs.submit_at(mv::background_generation, [&](const mv::job_context&) {
    started.store(true, std::memory_order_release);
    while (!release.load(std::memory_order_acquire)) std::this_thread::sleep_for(1ms);
    return mv::status::ok;
  });
  REQUIRE(wait_for([&] { return started.load(std::memory_order_acquire); }));

  auto record = [&](int tag) {
    return [&, tag](const mv::job_context&) {
      std::lock_guard lock(mutex);
      ran.push_back(tag);
      return mv::status::ok;
    };
  };
  for (int i = 0; i < 50; ++i) jobs.submit_at(mv::background_generation, record(i));
  jobs.submit_front(mv::background_generation, record(1001));
  jobs.submit_front(mv::background_generation, record(1000));

  release.store(true, std::memory_order_release);
  REQUIRE(wait_for([&] {
    std::lock_guard lock(mutex);
    return ran.size() == 52;
  }));
  std::lock_guard lock(mutex);
  CHECK(ran[0] == 1000);
  CHECK(ran[1] == 1001);
  for (int i = 0; i < 50; ++i) CHECK(ran[static_cast<std::size_t>(i) + 2] == i);
  jobs.shutdown();
}

TEST_CASE("workers run at the platform's job priority", "[core][jobs][priority]") {
  // Issue #170: name, priority and QoS moved behind core/job_system_platform.h.
  // Apple: a view-tied job runs at USER_INITIATED (the performance cores), a
  // background one at UTILITY. Windows: every worker is below normal. Linux:
  // every worker is named mv.worker and runs five nice levels below the thread
  // that started the pool (capped at 19).
#if defined(__linux__)
  errno = 0;
  const int starter_nice = ::getpriority(PRIO_PROCESS, static_cast<id_t>(::gettid()));
  REQUIRE(errno == 0);
  const int worker_nice = starter_nice + 5 > 19 ? 19 : starter_nice + 5;
  std::atomic<bool> named{false};
#endif
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);
  std::atomic<int> foreground{-100}, background{-100};
  std::atomic<int> done{0};
  auto observe = [&](std::atomic<int>& into) {
    return [&](const mv::job_context&) {
#if defined(__APPLE__)
      into.store(static_cast<int>(qos_class_self()));
#elif defined(_WIN32)
      into.store(::GetThreadPriority(::GetCurrentThread()));
#elif defined(__linux__)
      into.store(::getpriority(PRIO_PROCESS, static_cast<id_t>(::gettid())));
      char name[16] = {};
      if (pthread_getname_np(pthread_self(), name, sizeof name) == 0 &&
          std::strcmp(name, "mv.worker") == 0)
        named.store(true);
#else
      into.store(0);
#endif
      return mv::status::ok;
    };
  };
  auto count = [&](mv::job_id, mv::generation, mv::status) { done.fetch_add(1); };
  // Background first, then foreground, then background again: the class
  // switches both ways on the one worker.
  jobs.submit_at(mv::background_generation, observe(background), count);
  REQUIRE(wait_for([&] { return done.load() == 1; }));
  const int first_background = background.load();
  jobs.submit(observe(foreground), count);
  jobs.submit_at(mv::background_generation, observe(background), count);
  REQUIRE(wait_for([&] { return done.load() == 3; }));
#if defined(__APPLE__)
  CHECK(first_background == static_cast<int>(QOS_CLASS_UTILITY));
  CHECK(foreground.load() == static_cast<int>(QOS_CLASS_USER_INITIATED));
  CHECK(background.load() == static_cast<int>(QOS_CLASS_UTILITY));
#elif defined(_WIN32)
  CHECK(first_background == THREAD_PRIORITY_BELOW_NORMAL);
  CHECK(foreground.load() == THREAD_PRIORITY_BELOW_NORMAL);
  CHECK(background.load() == THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__linux__)
  CHECK(first_background == worker_nice);
  CHECK(foreground.load() == worker_nice);
  CHECK(background.load() == worker_nice);
  CHECK(named.load());
#else
  (void)first_background;
#endif
  jobs.shutdown();
}

// Issue #170: the pool's own per-job cost (queue, platform hooks, autorelease
// scope, completion) with job bodies that do nothing. Four workers, 100,000
// jobs per round, median of 9 rounds. "mixed" alternates the foreground and
// background lanes, so on Apple every job switches QoS class.
// Not part of the normal run: mv_tests "[.perf-bench]".
TEST_CASE("job system per-job overhead", "[.perf-bench]") {
  constexpr int kJobs = 100000;
  constexpr int kRounds = 9;
  auto run = [&](bool mixed) {
    std::vector<double> ns_per_job;
    for (int round = 0; round < kRounds; ++round) {
      mv::job_system jobs;
      REQUIRE(jobs.start(4) == mv::status::ok);
      std::atomic<int> done{0};
      const auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < kJobs; ++i) {
        const mv::generation gen =
            mixed && (i & 1) ? mv::background_generation : jobs.current_generation();
        jobs.submit_at(gen, [](const mv::job_context&) { return mv::status::ok; },
                       [&](mv::job_id, mv::generation, mv::status) {
                         done.fetch_add(1, std::memory_order_relaxed);
                       });
      }
      while (done.load(std::memory_order_relaxed) != kJobs) std::this_thread::yield();
      const auto t1 = std::chrono::steady_clock::now();
      ns_per_job.push_back(
          static_cast<double>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
          kJobs);
      jobs.shutdown();
    }
    std::sort(ns_per_job.begin(), ns_per_job.end());
    return ns_per_job[ns_per_job.size() / 2];
  };
  const double fg = run(false);
  const double mixed = run(true);
  std::printf("job_system: 4 workers, %d empty jobs: foreground %.1f ns/job, mixed lanes %.1f ns/job\n",
              kJobs, fg, mixed);
}

TEST_CASE("a foreground job gets a worker while the background sweep holds the rest",
          "[core][jobs][priority]") {
  // Issue #160: the lanes used to order dequeues only. Once every worker had
  // started a thumbnail (generation 0, never cancelled mid-run), the photo
  // just arrowed to waited for one of them to finish.
  mv::job_system jobs;
  REQUIRE(jobs.start(3) == mv::status::ok);

  std::atomic<bool> release{false};
  std::atomic<int> started{0};
  std::atomic<int> finished{0};
  constexpr int sweep = 10;
  for (int i = 0; i < sweep; ++i) {
    jobs.submit_at(mv::background_generation, [&](const mv::job_context&) {
      started.fetch_add(1);
      while (!release.load(std::memory_order_acquire)) std::this_thread::sleep_for(1ms);
      finished.fetch_add(1);
      return mv::status::ok;
    });
  }
  // Two of three workers take background work; the third stays free.
  REQUIRE(wait_for([&] { return started.load() == 2; }));
  std::this_thread::sleep_for(50ms);
  CHECK(started.load() == 2);

  std::atomic<bool> view_ran{false};
  jobs.submit([&](const mv::job_context&) {
    view_ran.store(true);
    return mv::status::ok;
  });
  CHECK(wait_for([&] { return view_ran.load(); }, 2s));
  CHECK(started.load() == 2);  // still nothing released

  release.store(true, std::memory_order_release);
  REQUIRE(wait_for([&] { return finished.load() == sweep; }));
  jobs.shutdown();
}

TEST_CASE("one worker still runs background work", "[core][jobs][priority]") {
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);
  std::atomic<int> ran{0};
  for (int i = 0; i < 20; ++i) {
    jobs.submit_at(mv::background_generation, [&](const mv::job_context&) {
      ran.fetch_add(1);
      return mv::status::ok;
    });
  }
  REQUIRE(wait_for([&] { return ran.load() == 20; }));
  jobs.shutdown();
}

// Issue #160's cost: how long a view-tied job waits for a worker while a
// background sweep of 60 ms jobs (a RAW thumbnail, a clip poster) fills the
// pool. Two workers, a four-core PC's pool (cores - 2). The sweep jobs sleep
// rather than spin, so the number is the queue policy, not CPU contention.
// Not part of the normal run: mv_tests "[.perf-bench]".
TEST_CASE("foreground start latency under a background sweep", "[.perf-bench]") {
  mv::job_system jobs;
  REQUIRE(jobs.start(2) == mv::status::ok);
  const std::uint32_t workers = jobs.worker_count();
  std::atomic<int> sweep_started{0};
  // Keep the background lane topped up for the whole measurement.
  std::atomic<int> in_queue{0};
  auto one = [&](const mv::job_context&) {
    sweep_started.fetch_add(1);
    std::this_thread::sleep_for(60ms);
    in_queue.fetch_sub(1);
    return mv::status::ok;
  };
  auto top_up = [&] {
    while (in_queue.load() < static_cast<int>(workers) * 4) {
      in_queue.fetch_add(1);
      jobs.submit_at(mv::background_generation, one);
    }
  };
  top_up();
  REQUIRE(wait_for([&] { return sweep_started.load() > 0; }));
  std::this_thread::sleep_for(50ms);

  std::vector<double> waits;
  for (int i = 0; i < 40; ++i) {
    top_up();
    std::atomic<bool> ran{false};
    std::atomic<std::int64_t> start_ns{0};
    const auto t0 = std::chrono::steady_clock::now();
    jobs.submit([&](const mv::job_context&) {
      start_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now() - t0)
                         .count());
      ran.store(true);
      return mv::status::ok;
    });
    REQUIRE(wait_for([&] { return ran.load(); }));
    waits.push_back(static_cast<double>(start_ns.load()) / 1e6);
    std::this_thread::sleep_for(17ms);  // land at a different point in the sweep
  }
  std::sort(waits.begin(), waits.end());
  std::printf("job_system: %u workers, foreground start under a 60 ms background sweep: "
              "median %.3f ms, p90 %.3f ms, max %.3f ms\n",
              workers, waits[waits.size() / 2], waits[waits.size() * 9 / 10], waits.back());
  jobs.shutdown();
}

#if !defined(__APPLE__)
TEST_CASE("parallel bands run at their caller's thread priority", "[core][parallel]") {
  // A band started at the default NORMAL outranked a below-normal pool worker
  // and competed with the UI thread. One step below the start: from NORMAL
  // that is THREAD_PRIORITY_BELOW_NORMAL (-1) on Windows, one nice level on
  // Linux. On a thread of its own: Linux cannot take a thread's nice back down
  // without privilege, so the test must not leave the thread that runs the
  // rest of the suite below normal.
  namespace d = mv::core::detail;
  std::mutex m;
  std::vector<int> seen;
  int wanted = 0;
  int lowered = 0;
  std::thread caller([&] {
    wanted = d::current_thread_priority() - 1;
    d::set_current_thread_priority(wanted);
    lowered = d::current_thread_priority();
    mv::core::parallel_bands(64, 1, [&](std::size_t, std::size_t) {
      const int p = d::current_thread_priority();
      std::lock_guard lock(m);
      seen.push_back(p);
    });
  });
  caller.join();
  REQUIRE(lowered == wanted);
  REQUIRE_FALSE(seen.empty());
  for (int p : seen) CHECK(p == wanted);
}
#endif
