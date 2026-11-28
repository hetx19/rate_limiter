// Throughput microbenchmark: mutex TokenBucket vs lock-free CAS GCRA.
// High capacity and rate keep admission paths open, isolating synchronization overhead.

#include <rl/clock.hpp>
#include <rl/gcra.hpp>
#include <rl/token_bucket.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Duration = std::chrono::duration<double>;

static constexpr int WARMUP_MS = 200;
static constexpr int MEASURE_MS = 1000;
static constexpr double BENCH_B = 1'000'000.0;
static constexpr double BENCH_R = 1'000'000'000.0;

static long run_contention(int num_threads, int duration_ms,
                           std::function<bool()> acquire_fn) {
  std::atomic<long> total{0};
  const auto deadline_dur = std::chrono::milliseconds(duration_ms);
  const auto start = Clock::now();

  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(num_threads));

  for (int i = 0; i < num_threads; ++i) {
    threads.emplace_back([&] {
      long local = 0;
      while (Clock::now() - start < deadline_dur) {
        if (acquire_fn())
          ++local;
      }
      total.fetch_add(local, std::memory_order_relaxed);
    });
  }
  for (auto &t : threads)
    t.join();
  return total.load();
}

static void measure(const char *label, int threads, int warmup_ms,
                    int measure_ms, std::function<bool()> fn) {
  run_contention(threads, warmup_ms, fn);

  const auto t0 = Clock::now();
  const long ops = run_contention(threads, measure_ms, fn);
  const auto t1 = Clock::now();
  const double ns = Duration(t1 - t0).count() * 1.0e9;
  const double nop = (ops > 0) ? (ns / static_cast<double>(ops)) : 0.0;

  std::printf("  %-26s  threads=%d  ns/op=%7.1f  total_ops=%ld\n", label,
              threads, nop, ops);
}

int main() {
  rl::SteadyClock clock_tb;
  rl::SteadyClock clock_gcra;

  rl::TokenBucket tb{BENCH_B, BENCH_R, clock_tb};
  rl::Gcra gcra{BENCH_B, BENCH_R, clock_gcra};

  std::printf("==========================================================\n");
  std::printf(" Microbenchmark: mutex TokenBucket vs CAS GCRA\n");
  std::printf(" Warmup: %d ms  |  Measure: %d ms per configuration\n",
              WARMUP_MS, MEASURE_MS);
  std::printf(" Capacity=%.0f  Rate=%.0e tokens/s (all requests admitted)\n",
              BENCH_B, BENCH_R);
  std::printf(" is_lock_free(int64_t)=%s\n",
              rl::Gcra::atomic_is_lock_free() ? "true" : "false");
  std::printf("==========================================================\n\n");

  std::printf("--- TokenBucket (mutex) ---\n");
  for (int t : {1, 2, 4, 8}) {
    measure("TokenBucket(mutex)", t, WARMUP_MS, MEASURE_MS,
            [&] { return tb.try_acquire(1.0); });
  }

  std::printf("\n--- GCRA (CAS / lock-free) ---\n");
  for (int t : {1, 2, 4, 8}) {
    measure("Gcra(CAS)", t, WARMUP_MS, MEASURE_MS,
            [&] { return gcra.try_acquire(1.0); });
  }

  std::printf("\nNote: results are from a single run on this machine.\n");
  std::printf("Commit the output of this binary under "
              "bench/results/<date>-<commit>/\n");
  std::printf(
      "Do not interpret ns/op differences without three repeated runs.\n");
  return 0;
}
