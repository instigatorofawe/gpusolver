#if defined(__APPLE__)
#include <malloc/malloc.h>
#endif
#include <pthread.h>
#if defined(__linux__)
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "alloc_counter.hpp"
#include "gpusolver/thread_pool.hpp"
#include "test_framework.hpp"

using gs::test::g_allocs;
using gs::test::g_count_allocs;

namespace {

gs::ThreadPoolOptions opts(int n, std::int64_t spin_ns = 100'000, std::size_t scratch = 0) {
  gs::ThreadPoolOptions o;
  o.num_threads = n;
  o.spin_ns = spin_ns;
  o.scratch_bytes = scratch;
  return o;
}

// Every index in [begin, end) is visited exactly once, with a valid worker index.
void check_coverage(gs::ThreadPool& pool, std::size_t begin, std::size_t end, std::size_t grain,
                    bool chunked) {
  std::vector<std::atomic<int>> hits(end);
  std::atomic<int> bad_worker{0};
  if (chunked) {
    pool.parallel_for(begin, end, grain, [&](std::size_t b, std::size_t e, int w) {
      if (w < 0 || w >= pool.num_threads()) bad_worker.fetch_add(1);
      for (std::size_t i = b; i < e; ++i) hits[i].fetch_add(1, std::memory_order_relaxed);
    });
  } else {
    pool.parallel_for(begin, end, grain, [&](std::size_t i, int w) {
      if (w < 0 || w >= pool.num_threads()) bad_worker.fetch_add(1);
      hits[i].fetch_add(1, std::memory_order_relaxed);
    });
  }
  int wrong = 0;
  for (std::size_t i = 0; i < end; ++i) wrong += hits[i].load() != (i >= begin ? 1 : 0);
  CHECK_EQ(wrong, 0);
  CHECK_EQ(bad_worker.load(), 0);
}

}  // namespace

TEST(thread_pool_topology) {
  const gs::CpuTopology t = gs::cpu_topology();
  CHECK(t.logical_cpus >= 1);
  CHECK(t.performance_cores >= 1);
  CHECK(t.performance_cores + t.efficiency_cores <= t.logical_cpus);
  CHECK_EQ(gs::default_thread_count(), t.logical_cpus);
  gs::ThreadPool pool;
  CHECK_EQ(pool.num_threads(), gs::default_thread_count());
}

TEST(thread_pool_parallel_for_covers_each_index_once) {
  for (int n : {1, 2, 4, 12}) {
    for (std::int64_t spin : {std::int64_t(0), std::int64_t(100'000)}) {
      gs::ThreadPool pool(opts(n, spin));
      CHECK_EQ(pool.num_threads(), n);
      for (std::size_t size : {std::size_t(1), std::size_t(7), std::size_t(12), std::size_t(100),
                               std::size_t(2000), std::size_t(10007)}) {
        for (std::size_t grain : {std::size_t(0), std::size_t(1), std::size_t(3), std::size_t(64),
                                  std::size_t(100000), SIZE_MAX}) {
          check_coverage(pool, 0, size, grain, false);
          check_coverage(pool, size / 3, size, grain, true);
        }
      }
      pool.parallel_for(5, 5, 1, [&](std::size_t, int) { CHECK(false); });  // empty range: no call
    }
  }
}

TEST(thread_pool_huge_grain_and_range_end_do_not_overflow) {
  for (int n : {1, 4, 12}) {
    gs::ThreadPool pool(opts(n));
    // Ranges ending at SIZE_MAX: chunk ends must not wrap around.
    constexpr std::size_t kLen = 11;
    const std::size_t begin = SIZE_MAX - kLen;
    for (std::size_t grain : {std::size_t(0), std::size_t(1), std::size_t(4), SIZE_MAX - 1, SIZE_MAX}) {
      std::vector<std::atomic<int>> hits(kLen);
      std::atomic<int> out_of_range{0};
      pool.parallel_for(begin, SIZE_MAX, grain, [&](std::size_t i, int) {
        if (i < begin) {
          out_of_range.fetch_add(1);
          return;
        }
        hits[i - begin].fetch_add(1);
      });
      int wrong = 0;
      for (auto& h : hits) wrong += h.load() != 1;
      CHECK_EQ(wrong, 0);
      CHECK_EQ(out_of_range.load(), 0);
    }
    // The same inside a team, plus SIZE_MAX as "one chunk" for a small level.
    for (int rep = 0; rep < 20; ++rep) {
      std::atomic<int> items{0}, bad{0};
      pool.team([&](gs::Team& t) {
        t.for_each(0, 10, SIZE_MAX, [&](std::size_t, int) { items.fetch_add(1); });
        t.for_each(begin, SIZE_MAX, SIZE_MAX - 1, [&](std::size_t i, int) {
          bad.fetch_add(i < begin);
          items.fetch_add(1);
        });
        t.for_each(begin, SIZE_MAX, 3, [&](std::size_t i, int) {
          bad.fetch_add(i < begin);
          items.fetch_add(1);
        });
      });
      CHECK_EQ(items.load(), int(10 + 2 * kLen));
      CHECK_EQ(bad.load(), 0);
    }
  }
}

TEST(thread_pool_repeated_calls) {
  for (std::int64_t spin : {std::int64_t(0), std::int64_t(100'000)}) {
    gs::ThreadPool pool(opts(12, spin));
    std::atomic<long> sum{0};
    long expect = 0;
    for (int rep = 0; rep < 3000; ++rep) {
      const std::size_t n = std::size_t(rep % 37) + 1;
      pool.parallel_for(0, n, 1,
                        [&](std::size_t i, int) { sum.fetch_add(long(i) + 1, std::memory_order_relaxed); });
      expect += long(n * (n + 1) / 2);
    }
    CHECK_EQ(sum.load(), expect);
  }
}

TEST(thread_pool_uses_several_workers) {
  gs::ThreadPool pool(opts(4));
  std::vector<std::atomic<int>> by_worker(4);
  for (int rep = 0; rep < 50; ++rep)
    pool.parallel_for(0, 4000, 1, [&](std::size_t, int w) {
      by_worker[std::size_t(w)].fetch_add(1);
      for (volatile int k = 0; k < 200; k = k + 1) {
      }
    });
  int used = 0;
  for (auto& c : by_worker) used += c.load() > 0;
  CHECK(used >= 2);
}

TEST(thread_pool_scratch_is_per_worker_and_aligned) {
  gs::ThreadPool pool(opts(6, 100'000, 1000));
  CHECK_EQ(pool.scratch(0).size(), std::size_t(1000));
  for (int w = 0; w < 6; ++w) {
    CHECK_EQ(reinterpret_cast<std::uintptr_t>(pool.scratch(w).data()) % gs::kCacheLine, std::uintptr_t(0));
    if (w) CHECK(pool.scratch(w).data() >= pool.scratch(w - 1).data() + 1000);
    for (std::byte b : pool.scratch(w)) CHECK(b == std::byte{0});
  }
  // Each worker writes its own id over its whole scratch; nothing overlaps.
  std::atomic<int> bad{0};
  pool.parallel_for(0, 600, 1, [&](std::size_t, int w) {
    int* s = pool.scratch_as<int>(w);
    for (int k = 0; k < 250; ++k) s[k] = w;
    for (int k = 0; k < 250; ++k) bad.fetch_add(s[k] != w);
  });
  CHECK_EQ(bad.load(), 0);
  pool.resize_scratch(64);
  CHECK_EQ(pool.scratch(5).size(), std::size_t(64));
  CHECK_EQ(reinterpret_cast<std::uintptr_t>(pool.scratch(5).data()) % gs::kCacheLine, std::uintptr_t(0));
}

// Level-synchronous passes: level l reads values written by other workers at level l - 1.
TEST(thread_pool_team_levels_with_barriers) {
  constexpr int kLevels = 40;
  constexpr std::size_t kWidth = 257;
  for (int n : {1, 3, 12}) {
    for (std::int64_t spin : {std::int64_t(0), std::int64_t(100'000)}) {
      gs::ThreadPool pool(opts(n, spin));
      std::vector<std::vector<long>> v(kLevels, std::vector<long>(kWidth, 0));
      for (std::size_t i = 0; i < kWidth; ++i) v[0][i] = long(i);
      std::atomic<int> calls{0};
      std::vector<std::atomic<int>> seen_worker(static_cast<std::size_t>(n));
      pool.team([&](gs::Team& t) {
        calls.fetch_add(1);
        seen_worker[std::size_t(t.worker())].fetch_add(1);
        for (int l = 1; l < kLevels; ++l)
          t.for_each(0, kWidth, 1 + std::size_t(l % 5), [&](std::size_t i, int) {
            v[l][i] = v[l - 1][(i + 1) % kWidth] + v[l - 1][(i + kWidth - 1) % kWidth];
          });
      });
      CHECK_EQ(calls.load(), n);
      for (int w = 0; w < n; ++w) CHECK_EQ(seen_worker[std::size_t(w)].load(), 1);
      // Serial reference.
      std::vector<long> a(kWidth), b(kWidth);
      for (std::size_t i = 0; i < kWidth; ++i) a[i] = long(i);
      for (int l = 1; l < kLevels; ++l) {
        for (std::size_t i = 0; i < kWidth; ++i) b[i] = a[(i + 1) % kWidth] + a[(i + kWidth - 1) % kWidth];
        a.swap(b);
      }
      int wrong = 0;
      for (std::size_t i = 0; i < kWidth; ++i) wrong += v[kLevels - 1][i] != a[i];
      CHECK_EQ(wrong, 0);
    }
  }
}

// Levels complete when their items are done; a participant that shows up late skips finished levels.
TEST(thread_pool_team_levels_tolerate_late_participants) {
  gs::ThreadPool pool(opts(6, 0));
  constexpr int kLevels = 30;
  std::vector<long> acc(64, 0);
  std::vector<int> level_order;  // written by single(): one entry per level, in order
  std::atomic<int> late_items{0};
  pool.team([&](gs::Team& t) {
    if (t.worker() == 5) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    for (int l = 0; l < kLevels; ++l) {
      t.for_each(0, acc.size(), 1, [&](std::size_t i, int w) {
        acc[i] += l;  // read-modify-write: level l must see level l - 1 complete
        if (w == 5) late_items.fetch_add(1);
      });
      t.single([&] { level_order.push_back(l); });
    }
  });
  int wrong = 0;
  for (long v : acc) wrong += v != long(kLevels) * (kLevels - 1) / 2;
  CHECK_EQ(wrong, 0);
  CHECK_EQ(int(level_order.size()), kLevels);
  for (int l = 0; l < int(level_order.size()); ++l) CHECK_EQ(level_order[std::size_t(l)], l);
  CHECK(late_items.load() < kLevels * 64);  // the sleeper did not do all the work
}

// Random delays between levels (participants falling behind by several levels): every item of every level
// runs exactly once and levels stay ordered.
TEST(thread_pool_team_random_delays_exactly_once) {
  constexpr int kLevels = 120;
  for (std::int64_t spin : {std::int64_t(0), std::int64_t(20'000)}) {
    gs::ThreadPool pool(opts(12, spin));
    std::vector<std::atomic<int>> hits(std::size_t(kLevels) * 16);
    std::atomic<int> order_errors{0};
    std::atomic<int> completed_level{-1};
    pool.team([&](gs::Team& t) {
      std::uint32_t rng = 0x9E3779B9u * std::uint32_t(t.worker() + 1);
      for (int l = 0; l < kLevels; ++l) {
        rng = rng * 1664525u + 1013904223u;
        if ((rng >> 24) < 40) std::this_thread::sleep_for(std::chrono::microseconds((rng >> 8) % 300));
        const std::size_t width = std::size_t(l % 16) + (l % 5 == 0 ? 0 : 1);  // some empty levels
        t.for_each(0, width, 1, [&](std::size_t i, int) {
          if (completed_level.load() != l - 1) order_errors.fetch_add(1);
          hits[std::size_t(l) * 16 + i].fetch_add(1);
        });
        t.single([&] { completed_level.store(l); });
      }
    });
    int wrong = 0;
    for (int l = 0; l < kLevels; ++l) {
      const std::size_t width = std::size_t(l % 16) + (l % 5 == 0 ? 0 : 1);
      for (std::size_t i = 0; i < 16; ++i)
        wrong += hits[std::size_t(l) * 16 + i].load() != (i < width ? 1 : 0);
    }
    CHECK_EQ(wrong, 0);
    CHECK_EQ(order_errors.load(), 0);
    CHECK_EQ(completed_level.load(), kLevels - 1);
  }
}

TEST(thread_pool_team_empty_levels_and_single) {
  for (int n : {1, 2, 12}) {
    gs::ThreadPool pool(opts(n, 0));
    for (int rep = 0; rep < 30; ++rep) {
      std::atomic<int> singles{0}, items{0};
      pool.team([&](gs::Team& t) {
        for (int l = 0; l < 100; ++l) {
          t.for_each(7, 7, 0, [&](std::size_t, int) { items.fetch_add(1000); });  // empty level
          t.single([&] { singles.fetch_add(1); });
          t.for_each(0, std::size_t(l % 3), 1, [&](std::size_t, int) { items.fetch_add(1); });
        }
      });
      CHECK_EQ(singles.load(), 100);
      CHECK_EQ(items.load(), 99);  // sum over l of l % 3
    }
  }
}

TEST(thread_pool_team_barrier_counts) {
  gs::ThreadPool pool(opts(12, 0));
  for (int rep = 0; rep < 200; ++rep) {
    std::atomic<int> arrived{0};
    std::atomic<int> bad{0};
    pool.team([&](gs::Team& t) {
      for (int phase = 1; phase <= 5; ++phase) {
        arrived.fetch_add(1);
        t.barrier();
        if (arrived.load() != phase * t.size()) bad.fetch_add(1);
        t.barrier();
      }
    });
    CHECK_EQ(bad.load(), 0);
    CHECK_EQ(arrived.load(), 5 * 12);
  }
}

TEST(thread_pool_nested_calls_run_inline) {
  gs::ThreadPool pool(opts(8));
  std::atomic<int> mismatched{0}, inner_calls{0};
  pool.parallel_for(0, 64, 1, [&](std::size_t, int w) {
    CHECK_EQ(pool.current_worker(), w);
    pool.parallel_for(0, 10, 1, [&](std::size_t, int w2) {
      inner_calls.fetch_add(1);
      if (w2 != w) mismatched.fetch_add(1);
    });
    pool.team([&](gs::Team& t) {
      if (t.size() != 1 || t.worker() != w) mismatched.fetch_add(1);
      t.barrier();
      t.for_each(0, 3, 0, [&](std::size_t, int w3) { mismatched.fetch_add(w3 != w); });
    });
  });
  CHECK_EQ(inner_calls.load(), 640);
  CHECK_EQ(mismatched.load(), 0);
  CHECK_EQ(pool.current_worker(), -1);
  // parallel_for inside a team body is inline too.
  std::atomic<int> count{0};
  pool.team([&](gs::Team& t) {
    pool.parallel_for(0, 5, 1, [&](std::size_t, int w) {
      mismatched.fetch_add(w != t.worker());
      count.fetch_add(1);
    });
  });
  CHECK_EQ(count.load(), 8 * 5);
  CHECK_EQ(mismatched.load(), 0);
  // A different pool can be driven from inside a body.
  gs::ThreadPool other(opts(2));
  std::atomic<int> other_count{0};
  pool.parallel_for(0, 4, 1, [&](std::size_t, int) {
    static std::atomic<bool> busy{false};
    if (busy.exchange(true)) return;  // one master at a time for `other`
    other.parallel_for(0, 100, 1, [&](std::size_t, int) { other_count.fetch_add(1); });
    busy.store(false);
  });
  CHECK(other_count.load() >= 100);
}

TEST(thread_pool_exception_propagates_and_pool_recovers) {
  for (std::int64_t spin : {std::int64_t(0), std::int64_t(100'000)}) {
    gs::ThreadPool pool(opts(12, spin));
    for (int rep = 0; rep < 20; ++rep) {
      std::atomic<int> ran{0};
      bool caught = false;
      try {
        pool.parallel_for(0, 1000, 1, [&](std::size_t i, int) {
          ran.fetch_add(1);
          if (i == 37) throw std::runtime_error("boom");
        });
      } catch (const std::runtime_error& e) {
        caught = std::string(e.what()) == "boom";
      }
      CHECK(caught);
      CHECK(ran.load() >= 1);
      CHECK(ran.load() <= 1000);
      check_coverage(pool, 0, 500, 0, false);  // usable afterwards
    }
  }
}

TEST(thread_pool_team_exception_breaks_barrier) {
  for (std::int64_t spin : {std::int64_t(0), std::int64_t(100'000)}) {
    gs::ThreadPool pool(opts(12, spin));
    for (int rep = 0; rep < 20; ++rep) {
      std::atomic<int> after{0};
      bool caught = false;
      try {
        pool.team([&](gs::Team& t) {
          t.barrier();
          if (t.worker() == rep % 12) throw std::runtime_error("level failed");
          t.barrier();  // the thrower never arrives: the others must not deadlock
          t.for_each(0, 100, 1, [&](std::size_t, int) {});
          after.fetch_add(1);
        });
      } catch (const std::runtime_error& e) {
        caught = std::string(e.what()) == "level failed";
      }
      CHECK(caught);
      CHECK_EQ(after.load(), 0);
      // Exception inside a team for_each body.
      caught = false;
      try {
        pool.team([&](gs::Team& t) {
          t.for_each(0, 1000, 1, [&](std::size_t i, int) {
            if (i == 500) throw std::logic_error("in loop");
          });
          after.fetch_add(1);
        });
      } catch (const std::logic_error& e) {
        caught = std::string(e.what()) == "in loop";
      }
      CHECK(caught);
      CHECK_EQ(after.load(), 0);
      // The pool works afterwards, including barriers.
      std::atomic<int> n{0};
      pool.team([&](gs::Team& t) {
        t.barrier();
        n.fetch_add(1);
        t.barrier();
      });
      CHECK_EQ(n.load(), 12);
    }
  }
}

// A body that catches the exception of one of its own items and carries on must not hang the team: the
// region is broken when the item throws, the body's next sync point unwinds, and `team` rethrows the item's
// exception.
TEST(thread_pool_team_body_catching_item_exception_does_not_hang) {
  for (std::int64_t spin : {std::int64_t(0), std::int64_t(100'000)}) {
    for (int n : {2, 4, 12}) {
      gs::ThreadPool pool(opts(n, spin));
      for (int rep = 0; rep < 20; ++rep) {
        // From for_each, then another for_each.
        std::atomic<int> caught_in_body{0}, after{0};
        bool caught = false;
        try {
          pool.team([&](gs::Team& t) {
            try {
              t.for_each(0, 100, 1, [&](std::size_t i, int) {
                if (i == 50) throw std::runtime_error("item");
              });
            } catch (const std::runtime_error&) {
              caught_in_body.fetch_add(1);
            }
            t.for_each(0, 100, 1, [](std::size_t, int) {});
            after.fetch_add(1);
          });
        } catch (const std::runtime_error& e) {
          caught = std::string(e.what()) == "item";
        }
        CHECK(caught);
        CHECK_EQ(caught_in_body.load(), 1);
        CHECK_EQ(after.load(), 0);

        // From single, then a barrier.
        caught_in_body = 0;
        caught = false;
        try {
          pool.team([&](gs::Team& t) {
            try {
              t.single([&] { throw std::runtime_error("single"); });
            } catch (const std::runtime_error&) {
              caught_in_body.fetch_add(1);
            }
            t.barrier();
            after.fetch_add(1);
          });
        } catch (const std::runtime_error& e) {
          caught = std::string(e.what()) == "single";
        }
        CHECK(caught);
        CHECK_EQ(caught_in_body.load(), 1);
        CHECK_EQ(after.load(), 0);

        // Caught, and the body then returns without another sync point: still reported.
        caught = false;
        try {
          pool.team([&](gs::Team& t) {
            try {
              t.for_each(0, 37, 0, [&](std::size_t i, int) {
                if (i == std::size_t(rep)) throw std::runtime_error("quiet");
              });
            } catch (const std::runtime_error&) {
            }
          });
        } catch (const std::runtime_error& e) {
          caught = std::string(e.what()) == "quiet";
        }
        CHECK(caught);

        // The pool is fine afterwards.
        std::atomic<int> items{0};
        pool.team([&](gs::Team& t) {
          t.for_each(0, 100, 1, [&](std::size_t, int) { items.fetch_add(1); });
          t.barrier();
          t.single([&] { items.fetch_add(1); });
        });
        CHECK_EQ(items.load(), 101);
      }
    }
  }
}

TEST(thread_pool_rejects_concurrent_masters) {
  gs::ThreadPool pool(opts(4));
  std::atomic<bool> inside{false}, release{false};
  std::thread a([&] {
    pool.parallel_for(0, 1, 1, [&](std::size_t, int) {
      inside.store(true);
      while (!release.load()) std::this_thread::yield();
    });
  });
  while (!inside.load()) std::this_thread::yield();
  bool threw = false;
  try {
    pool.parallel_for(0, 100, 1, [&](std::size_t, int) {});
  } catch (const std::logic_error&) {
    threw = true;
  }
  release.store(true);
  a.join();
  CHECK(threw);
  check_coverage(pool, 0, 100, 1, false);  // and the other thread can use it afterwards
}

TEST(thread_pool_no_allocation_per_call) {
  for (std::int64_t spin : {std::int64_t(0), std::int64_t(100'000)}) {
    gs::ThreadPool pool(opts(12, spin, 4096));
    std::vector<float> data(5000, 1.f);
    auto body = [&](std::size_t b, std::size_t e, int w) {
      float* s = pool.scratch_as<float>(w);
      for (std::size_t i = b; i < e; ++i) s[i % 1024] += data[i];
    };
    auto level = [&](gs::Team& t) {
      for (int l = 0; l < 4; ++l) t.for_each(0, data.size(), 0, body);
      t.barrier();
    };
    for (int rep = 0; rep < 20; ++rep) {  // warm up (thread-local storage, lazy runtime state)
      pool.parallel_for(0, data.size(), 0, body);
      pool.team(level);
    }
#if defined(__APPLE__)
    malloc_statistics_t before{}, after{};
    malloc_zone_statistics(nullptr, &before);
#endif
    g_allocs.store(0);
    g_count_allocs.store(true);
    for (int rep = 0; rep < 500; ++rep) {
      pool.parallel_for(0, data.size(), 0, body);
      pool.parallel_for(0, data.size(), 7, body);
      pool.team(level);
    }
    g_count_allocs.store(false);
    CHECK_EQ(g_allocs.load(), 0L);
#if defined(__APPLE__)  // also counts malloc calls that bypass operator new
    malloc_zone_statistics(nullptr, &after);
    CHECK_EQ(after.blocks_in_use, before.blocks_in_use);
#endif
    // The hook itself works: an allocation inside the window is counted.
    g_count_allocs.store(true);
    // Direct calls to the replaceable operator new cannot be elided (new-expressions can), so the probe
    // allocations always reach the hook.
    void* probe1 = ::operator new(16);
    void* probe2 = ::operator new(64);
    g_count_allocs.store(false);
    ::operator delete(probe1);
    ::operator delete(probe2);
    CHECK_EQ(g_allocs.load(), 2L);
#if defined(__APPLE__)
    CHECK_EQ(after.size_in_use, before.size_in_use);
#endif
  }
}

// ThreadPool::set_qos: the workers adopt the new class at their next join (GUI performance profiles).
TEST(thread_pool_set_qos) {
  gs::ThreadPoolOptions o;
  o.num_threads = 4;
  o.qos = gs::ThreadQos::kUserInteractive;
  gs::ThreadPool pool(o);
  using Q = std::optional<gs::ThreadQos>;
  std::vector<int> policy(4, -1), nice(4, -100);
  auto observed = [&] {
    std::vector<Q> seen(4);
    // Every worker must take part: a chunk waits (bounded) until all four have arrived, so the calling thread
    // cannot run all chunks alone while a loaded machine is slow to wake the others.
    std::atomic<unsigned> arrived{0};
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::duration<double>(5 * gs::test::time_scale());
    pool.parallel_for(0, 64, 1, [&](size_t, int w) {
      seen[size_t(w)] = gs::current_thread_qos();
#if defined(__linux__)
      policy[size_t(w)] = sched_getscheduler(0);
      nice[size_t(w)] = getpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)));
#endif
      arrived.fetch_or(1u << w);
      while (arrived.load() != 0xFu && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    });
    CHECK_EQ(arrived.load(), 0xFu);
    return seen;
  };
  // Worker 0 is the calling thread, whose class depends on how the process was launched (CI agents run it
  // at a set QoS); only the pool's own threads are checked.
  const auto first = observed();
  for (int w = 1; w < 4; ++w) CHECK(first[size_t(w)] == gs::ThreadQos::kUserInteractive || !first[size_t(w)]);
  pool.set_qos(gs::ThreadQos::kUtility);
  CHECK(pool.qos() == gs::ThreadQos::kUtility);
  const auto seen = observed();
  for (int w = 1; w < 4; ++w) CHECK(seen[size_t(w)] == gs::ThreadQos::kUtility || !seen[size_t(w)]);
  int utility = 0;
  for (int w = 1; w < 4; ++w) {
    utility += seen[size_t(w)] == gs::ThreadQos::kUtility;
#if defined(__linux__)  // kUtility maps to SCHED_BATCH at base nice + 10 (thread_pool.hpp)
    if (seen[size_t(w)] == gs::ThreadQos::kUtility) {
      CHECK_EQ(policy[size_t(w)], SCHED_BATCH);
      CHECK_EQ(nice[size_t(w)], gs::thread_qos_nice(gs::ThreadQos::kUtility));
    }
#endif
  }
  CHECK(utility >= 1);
}

// A pool made on a lowered thread, then raised (a GUI job thread after a Background solve, set to Max): the
// workers start at the base priority whatever their creator's class, and set_qos to a higher class replaces
// lowered workers (Linux nice values cannot come back up), so every worker reaches it.
TEST(thread_pool_qos_raise_after_lowered) {
  struct Look {
    std::optional<gs::ThreadQos> qos;
    int nice = -100, policy = -1;
  };
  std::vector<Look> seen;
  bool lowered_creator = false, set = false;
  std::vector<Look> low;
  std::thread t([&] {
    set = gs::set_current_thread_qos(gs::ThreadQos::kBackground);
    lowered_creator = gs::current_thread_below_base_priority();
    gs::ThreadPoolOptions o;
    o.num_threads = 3;
    o.qos = gs::ThreadQos::kUtility;
    gs::ThreadPool pool(o);
    auto observe = [&] {
      std::vector<Look> v(3);
      std::atomic<unsigned> arrived{0};
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::duration<double>(5 * gs::test::time_scale());
      pool.parallel_for(0, 64, 1, [&](size_t, int w) {
        v[size_t(w)].qos = gs::current_thread_qos();
#if defined(__linux__)
        v[size_t(w)].policy = sched_getscheduler(0);
        v[size_t(w)].nice = getpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)));
#endif
        arrived.fetch_or(1u << w);
        while (arrived.load() != 0x7u && std::chrono::steady_clock::now() < deadline)
          std::this_thread::sleep_for(std::chrono::microseconds(100));
      });
      return v;
    };
    low = observe();
    pool.set_qos(gs::ThreadQos::kUserInteractive);
    seen = observe();
  });
  t.join();
  CHECK(set);
  CHECK_EQ(low.size(), size_t(3));
  for (size_t w = 1; w < low.size(); ++w) CHECK(low[w].qos == gs::ThreadQos::kUtility);
#if defined(__linux__)
  CHECK(lowered_creator || gs::thread_qos_nice(gs::ThreadQos::kUserInteractive) == 19);  // run at nice 19
#else
  CHECK(!lowered_creator);
#endif
  CHECK_EQ(seen.size(), size_t(3));
  for (size_t w = 1; w < seen.size(); ++w) {
    CHECK(seen[w].qos == gs::ThreadQos::kUserInteractive);
#if defined(__linux__)
    CHECK_EQ(seen[w].nice, gs::thread_qos_nice(gs::ThreadQos::kUserInteractive));
    CHECK_EQ(seen[w].policy, SCHED_OTHER);
#endif
  }
}

#if defined(__linux__)
// start_thread_at_base_priority from a thread at nice 19 / SCHED_BATCH: the new thread is at the base.
TEST(thread_start_at_base_priority_linux) {
  int nice = -100, policy = -1;
  bool below_before = false, below_after = true, set = false;
  std::thread([&] {
    set = gs::set_current_thread_qos(gs::ThreadQos::kBackground);
    below_before = gs::current_thread_below_base_priority();
    gs::start_thread_at_base_priority([&] {
      nice = getpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)));
      policy = sched_getscheduler(0);
      below_after = gs::current_thread_below_base_priority();
    }).join();
  }).join();
  CHECK(set);
  CHECK(below_before || gs::thread_qos_nice(gs::ThreadQos::kUserInteractive) == 19);  // run at nice 19
  CHECK(!below_after);
  CHECK_EQ(nice, gs::thread_qos_nice(gs::ThreadQos::kUserInteractive));
  CHECK_EQ(policy, SCHED_OTHER);
}

// Linux classes (thread_pool.hpp): per-thread nice values above the process's base, SCHED_BATCH for utility
// and background; going down is always allowed, going back up only with CAP_SYS_NICE / RLIMIT_NICE, and a
// refused raise changes nothing.
TEST(thread_qos_linux_nice) {
  struct Seen {
    bool ok;
    int nice, policy;
    std::optional<gs::ThreadQos> qos;
  };
  std::vector<Seen> steps;
  bool raised = false;
  std::thread t([&] {  // a fresh thread: the test's main thread keeps its priority
    auto look = [&](bool ok) {
      steps.push_back({ok, getpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid))), sched_getscheduler(0),
                       gs::current_thread_qos()});
    };
    for (const gs::ThreadQos q :
         {gs::ThreadQos::kUserInteractive, gs::ThreadQos::kUserInitiated, gs::ThreadQos::kDefault,
          gs::ThreadQos::kUtility, gs::ThreadQos::kBackground})
      look(gs::set_current_thread_qos(q));
    raised = gs::set_current_thread_qos(gs::ThreadQos::kUserInitiated);
    look(raised);
  });
  t.join();
  CHECK_EQ(steps.size(), size_t(6));
  if (steps.size() != 6) return;
  const gs::ThreadQos order[] = {gs::ThreadQos::kUserInteractive, gs::ThreadQos::kUserInitiated,
                                 gs::ThreadQos::kDefault, gs::ThreadQos::kUtility,
                                 gs::ThreadQos::kBackground};
  // The first step may itself be a raise (a test runner below the process's base); the rest only go down.
  for (int i = 1; i < 5; ++i) {
    CHECK(steps[size_t(i)].ok);
    CHECK_EQ(steps[size_t(i)].nice, gs::thread_qos_nice(order[i]));
    CHECK(steps[size_t(i)].qos == order[i]);
    const bool batch = order[i] == gs::ThreadQos::kUtility || order[i] == gs::ThreadQos::kBackground;
    CHECK_EQ(steps[size_t(i)].policy, batch ? SCHED_BATCH : SCHED_OTHER);
    CHECK(gs::thread_qos_nice(order[i]) >= gs::thread_qos_nice(order[i - 1]));
  }
  CHECK(gs::thread_qos_nice(gs::ThreadQos::kUserInitiated) >
            gs::thread_qos_nice(gs::ThreadQos::kUserInteractive) ||
        gs::thread_qos_nice(gs::ThreadQos::kUserInteractive) == 19);
  const Seen& up = steps[5];
  if (raised) {  // privileged (CAP_SYS_NICE or RLIMIT_NICE)
    CHECK_EQ(up.nice, gs::thread_qos_nice(gs::ThreadQos::kUserInitiated));
    CHECK(up.qos == gs::ThreadQos::kUserInitiated);
    CHECK_EQ(up.policy, SCHED_OTHER);
  } else {  // refused: nothing changed
    CHECK_EQ(up.nice, steps[4].nice);
    CHECK(up.qos == gs::ThreadQos::kBackground);
    CHECK_EQ(up.policy, SCHED_BATCH);
  }
  std::printf("    nice per class from base %d: %d %d %d %d %d; raising back %s\n",
              gs::thread_qos_nice(gs::ThreadQos::kUserInteractive), steps[0].nice, steps[1].nice,
              steps[2].nice, steps[3].nice, steps[4].nice, raised ? "allowed" : "refused (unprivileged)");
}
#endif
