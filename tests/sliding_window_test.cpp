#include <rl/clock.hpp>
#include <rl/sliding_window.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace std::chrono_literals;

TEST(SlidingWindowLogTest, StartsEmpty) {
  rl::FakeClock clock;
  rl::SlidingWindowLog log{5, 1s, clock};
  EXPECT_EQ(log.count(), 0u);
}

TEST(SlidingWindowLogTest, AdmitsUpToLimitThenRejects) {
  rl::FakeClock clock;
  const std::size_t limit = 5;
  rl::SlidingWindowLog log{limit, 1s, clock};

  for (std::size_t i = 0; i < limit; ++i) {
    ASSERT_TRUE(log.try_acquire()) << "Request " << i << " should be admitted";
  }
  EXPECT_EQ(log.count(), limit);

  EXPECT_FALSE(log.try_acquire());
  EXPECT_EQ(log.count(), limit);
}

TEST(SlidingWindowLogTest, EvictsOldEntriesAsWindowSlides) {
  rl::FakeClock clock;
  const std::size_t limit = 3;
  rl::SlidingWindowLog log{limit, 1s, clock};

  for (std::size_t i = 0; i < limit; ++i) {
    ASSERT_TRUE(log.try_acquire());
  }
  EXPECT_EQ(log.count(), limit);

  // Closed interval [now - W, now]: entries at exactly now - W still count.
  clock.advance(1s);
  EXPECT_FALSE(log.try_acquire())
      << "Entries at exactly now-W are inside the window (closed interval)";

  // 1ns past W puts t=0 strictly before cutoff, freeing a slot.
  clock.advance(1ns);
  EXPECT_TRUE(log.try_acquire())
      << "Entries strictly before now-W must be evicted, freeing a slot";
}

TEST(SlidingWindowLogTest, InvalidConfigThrows) {
  rl::FakeClock clock;
  EXPECT_THROW(rl::SlidingWindowLog(0, 1s, clock), std::invalid_argument);
  EXPECT_THROW(rl::SlidingWindowLog(5, 0s, clock), std::invalid_argument);
  EXPECT_THROW(rl::SlidingWindowLog(5, -1s, clock), std::invalid_argument);
}

// Property check across seeded random arrivals: no window [t - W, t] exceeds limit.
TEST(SlidingWindowLogTest, NeverExceedsLimitProperty) {
  const std::size_t limit = 10;
  const auto W = 1s;
  const int N = 500;
  const int64_t T_ns = 10'000'000'000LL;
  const int64_t W_ns = 1'000'000'000LL;

  for (uint64_t seed : {42ULL, 137ULL, 1337ULL, 999ULL, 0ULL}) {
    rl::FakeClock clock;
    rl::SlidingWindowLog log{limit, W, clock};

    std::mt19937_64 rng{seed};
    std::uniform_int_distribution<int64_t> dist{0, T_ns};

    std::vector<int64_t> arrivals(static_cast<std::size_t>(N));
    for (auto &a : arrivals)
      a = dist(rng);
    std::sort(arrivals.begin(), arrivals.end());

    std::vector<int64_t> admitted;
    admitted.reserve(static_cast<std::size_t>(N));

    for (int64_t t_ns : arrivals) {
      clock.set(rl::Clock::time_point{} + std::chrono::nanoseconds{t_ns});
      if (log.try_acquire()) {
        admitted.push_back(t_ns);
      }

      // Independent O(N^2) oracle over external history to avoid trusting log eviction.
      const int64_t lo = t_ns - W_ns;
      int window_count = 0;
      for (int64_t a : admitted) {
        if (a >= lo && a <= t_ns)
          ++window_count;
      }
      ASSERT_LE(window_count, static_cast<int>(limit))
          << "Invariant violated: seed=" << seed << " t=" << t_ns
          << "ns, admits_in_window=" << window_count;
    }
  }
}

// Concurrent TSan check on deque synchronization under a real clock.
TEST(SlidingWindowLogTest, ConcurrentBoundedRealClock) {
  rl::SteadyClock clock;
  const std::size_t limit = 20;
  const auto W = 50ms;
  rl::SlidingWindowLog log{limit, W, clock};

  const int num_threads = 8;
  const auto test_duration = 200ms;

  std::atomic<long> total_admitted{0};
  const auto t0 = std::chrono::steady_clock::now();

  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(num_threads));

  for (int i = 0; i < num_threads; ++i) {
    threads.emplace_back([&] {
      while (std::chrono::steady_clock::now() - t0 < test_duration) {
        if (log.try_acquire()) {
          total_admitted.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto &t : threads)
    t.join();

  // Allows +2 windows for boundary alignment and thread scheduling jitter.
  const long bound =
      static_cast<long>(limit) * (static_cast<long>(test_duration / W) + 2);
  EXPECT_LE(total_admitted.load(), bound)
      << "total=" << total_admitted.load() << " bound=" << bound;
}

TEST(SlidingWindowCounterTest, AdmitsUpToLimitThenRejects) {
  rl::FakeClock clock;
  const std::size_t limit = 5;
  rl::SlidingWindowCounter counter{limit, 1s, clock};

  for (std::size_t i = 0; i < limit; ++i) {
    ASSERT_TRUE(counter.try_acquire())
        << "Request " << i << " should be admitted";
  }
  EXPECT_FALSE(counter.try_acquire());
}

TEST(SlidingWindowCounterTest, WindowRollsFreesCapacity) {
  rl::FakeClock clock;
  const std::size_t limit = 10;
  rl::SlidingWindowCounter counter{limit, 1s, clock};

  for (std::size_t i = 0; i < limit; ++i) {
    ASSERT_TRUE(counter.try_acquire());
  }
  EXPECT_FALSE(counter.try_acquire());

  // At 1.5 windows elapsed, weight = 0.5 halves prev_count_ (10 -> 5), freeing ~5 slots.
  clock.advance(1500ms);

  int new_admits = 0;
  for (int i = 0; i < 10; ++i) {
    if (counter.try_acquire())
      ++new_admits;
  }
  EXPECT_GT(new_admits, 0) << "Should admit some after window advance";
  EXPECT_LE(new_admits, static_cast<int>(limit)) << "Must not exceed limit";
}

TEST(SlidingWindowCounterTest, InvalidConfigThrows) {
  rl::FakeClock clock;
  EXPECT_THROW(rl::SlidingWindowCounter(0, 1s, clock), std::invalid_argument);
  EXPECT_THROW(rl::SlidingWindowCounter(5, 0s, clock), std::invalid_argument);
  EXPECT_THROW(rl::SlidingWindowCounter(5, -1s, clock), std::invalid_argument);
}

// Compares counter against exact log on the same arrival trace; checks documented error bound.
TEST(SlidingWindowCounterTest, TotalAdmissionsWithinDocumentedErrorOfLog) {
  const std::size_t limit = 10;
  const auto W = 1s;
  const int N = 500;
  const int64_t T_ns = 10'000'000'000LL;

  // Both limiters share one FakeClock timeline so timestamps match exactly.
  rl::FakeClock clock;
  rl::SlidingWindowLog log{limit, W, clock};
  rl::SlidingWindowCounter counter{limit, W, clock};

  std::mt19937_64 rng{42ULL};
  std::uniform_int_distribution<int64_t> dist{0, T_ns};

  std::vector<int64_t> arrivals(static_cast<std::size_t>(N));
  for (auto &a : arrivals)
    a = dist(rng);
  std::sort(arrivals.begin(), arrivals.end());

  int log_admits = 0;
  int counter_admits = 0;

  for (int64_t t_ns : arrivals) {
    clock.set(rl::Clock::time_point{} + std::chrono::nanoseconds{t_ns});
    if (log.try_acquire())
      ++log_admits;
    if (counter.try_acquire())
      ++counter_admits;
  }

  // Worst-case over-admission relative to the exact log is bounded by limit.
  EXPECT_LE(counter_admits, log_admits + static_cast<int>(limit))
      << "counter=" << counter_admits << " log=" << log_admits
      << " — over-admission exceeds documented limit error";

  std::cout << "[SlidingWindowCounter error] counter=" << counter_admits
            << " log=" << log_admits
            << " diff=" << (counter_admits - log_admits) << "\n";
}

// Shows FixedWindow admitting 2x limit across a boundary while sliding variants reject.
TEST(BoundaryBurstTest, FixedWindowBurstsAtBoundarySlidingVariantsDontTest) {
  const std::size_t limit = 5;
  const auto W = 1s;

  rl::FakeClock clock;

  rl::FixedWindow fw{limit, W, clock};
  rl::SlidingWindowLog swl{limit, W, clock};
  rl::SlidingWindowCounter swc{limit, W, clock};

  // Exhaust capacity just before the first window ends (t = 900ms).
  clock.advance(900ms);

  int fw_p1 = 0, swl_p1 = 0, swc_p1 = 0;
  for (int i = 0; i < static_cast<int>(limit); ++i) {
    if (fw.try_acquire())
      ++fw_p1;
    if (swl.try_acquire())
      ++swl_p1;
    if (swc.try_acquire())
      ++swc_p1;
  }
  EXPECT_EQ(fw_p1, static_cast<int>(limit))
      << "FixedWindow should fill at t=900ms";
  EXPECT_EQ(swl_p1, static_cast<int>(limit)) << "Log should fill at t=900ms";
  EXPECT_EQ(swc_p1, static_cast<int>(limit))
      << "Counter should fill at t=900ms";

  // Step onto the boundary (t = 1000ms) where FixedWindow resets.
  clock.advance(100ms);

  int fw_p2 = 0, swl_p2 = 0, swc_p2 = 0;
  for (int i = 0; i < static_cast<int>(limit); ++i) {
    if (fw.try_acquire())
      ++fw_p2;
    if (swl.try_acquire())
      ++swl_p2;
    if (swc.try_acquire())
      ++swc_p2;
  }

  EXPECT_EQ(fw_p2, static_cast<int>(limit))
      << "FixedWindow must admit again after window reset (boundary burst)";

  EXPECT_EQ(swl_p2, 0) << "SlidingWindowLog must reject: prior entries still "
                          "within [now-W, now]";

  EXPECT_EQ(swc_p2, 0)
      << "SlidingWindowCounter must reject: estimate equals limit";

  EXPECT_EQ(fw_p1 + fw_p2, static_cast<int>(2 * limit));
  EXPECT_EQ(swl_p1 + swl_p2, static_cast<int>(limit));
  EXPECT_EQ(swc_p1 + swc_p2, static_cast<int>(limit));

  std::cout << "[BoundaryBurst] FixedWindow=" << (fw_p1 + fw_p2)
            << " SWLog=" << (swl_p1 + swl_p2)
            << " SWCounter=" << (swc_p1 + swc_p2) << " (limit=" << limit
            << ")\n";
}
