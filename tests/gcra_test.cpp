#include <rl/clock.hpp>
#include <rl/gcra.hpp>

#include <atomic>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace std::chrono_literals;

// Verify hardware lock-freedom explicitly rather than assuming it per platform.
TEST(GcraTest, AtomicIsLockFreeOnThisPlatform) {
    const bool lf = rl::Gcra::atomic_is_lock_free();
    std::cout << "[is_lock_free] std::atomic<int64_t> lock-free = "
              << (lf ? "true" : "false") << "\n";
    EXPECT_TRUE(lf) << "std::atomic<int64_t> is not lock-free on this platform. "
                       "GCRA's lock-free claim is invalid here.";
}

TEST(GcraTest, StartsFull) {
    rl::FakeClock clock;
    rl::Gcra gcra{10.0, 1.0, clock};
    EXPECT_NEAR(gcra.available(), 10.0, 1e-6);
}

TEST(GcraTest, RefillsAtRate) {
    rl::FakeClock clock;
    const double capacity = 10.0;
    const double rate     = 5.0;
    rl::Gcra gcra{capacity, rate, clock};

    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(gcra.try_acquire(1.0));
    }
    EXPECT_NEAR(gcra.available(), 0.0, 1e-6);

    clock.advance(1s);
    ASSERT_TRUE(gcra.try_acquire(1.0));
    EXPECT_NEAR(gcra.available(), 4.0, 1e-6);
}

TEST(GcraTest, CapacityClampAfterLongIdle) {
    rl::FakeClock clock;
    const double capacity = 5.0;
    const double rate     = 2.0;
    rl::Gcra gcra{capacity, rate, clock};

    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(gcra.try_acquire(1.0));
    }

    clock.advance(10s);
    EXPECT_LE(gcra.available(), capacity + 1e-6);

    EXPECT_TRUE(gcra.try_acquire(capacity));
    EXPECT_NEAR(gcra.available(), 0.0, 1e-6);
}

TEST(GcraTest, RejectionConsumesNothing) {
    rl::FakeClock clock;
    rl::Gcra gcra{3.0, 1.0, clock};

    ASSERT_TRUE(gcra.try_acquire(2.0));
    const double before = gcra.available();

    EXPECT_FALSE(gcra.try_acquire(5.0));
    EXPECT_NEAR(gcra.available(), before, 1e-6);
}

TEST(GcraTest, InvalidConfigThrows) {
    rl::FakeClock clock;

    EXPECT_THROW(rl::Gcra(0.0,  1.0, clock), std::invalid_argument);
    EXPECT_THROW(rl::Gcra(-1.0, 1.0, clock), std::invalid_argument);
    EXPECT_THROW(rl::Gcra(1.0,  0.0, clock), std::invalid_argument);
    EXPECT_THROW(rl::Gcra(1.0, -1.0, clock), std::invalid_argument);
    EXPECT_THROW(
        rl::Gcra(std::numeric_limits<double>::quiet_NaN(), 1.0, clock),
        std::invalid_argument);
    EXPECT_THROW(
        rl::Gcra(1.0, std::numeric_limits<double>::quiet_NaN(), clock),
        std::invalid_argument);
}

// Property check: total admissions never exceed B + r*T across simulated steps.
TEST(GcraTest, AdmissionsBoundedByBurstPlusRateTimeT) {
    rl::FakeClock clock;
    const double B = 5.0;
    const double r = 2.0;
    rl::Gcra gcra{B, r, clock};

    const auto t0        = clock.now();
    double total_admitted = 0.0;

    for (int step = 0; step < 100; ++step) {
        clock.advance(100ms);
        if (gcra.try_acquire(1.0)) {
            ++total_admitted;
        }
        const double T     = std::chrono::duration<double>(clock.now() - t0).count();
        const double bound = B + r * T;
        EXPECT_LE(total_admitted, bound + 1e-9)
            << "Invariant violated at step " << step
            << ": admitted=" << total_admitted << " bound=" << bound;
    }
}

// Concurrent TSan check verifying the B + r*T bound under real clock contention.
TEST(GcraTest, MultiThreadAdmissionBoundRealClock) {
    rl::SteadyClock clock;
    const double B = 20.0;
    const double r = 100.0;
    rl::Gcra gcra{B, r, clock};

    const int num_threads    = 8;
    const auto test_duration = 200ms;

    std::atomic<long> total_admitted{0};
    const auto t0 = clock.now();

    std::vector<std::thread> threads;
    threads.reserve(num_threads);

    for (int i = 0; i < num_threads; ++i) {
        threads.emplace_back([&] {
            while (std::chrono::steady_clock::now() - t0 < test_duration) {
                if (gcra.try_acquire(1.0)) {
                    total_admitted.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    const double T     = std::chrono::duration<double>(clock.now() - t0).count();
    const double bound = B + r * T;
    // +1.0 covers integer nanosecond truncation vs double-precision bound math.
    EXPECT_LE(static_cast<double>(total_admitted.load()), bound + 1.0)
        << "total_admitted=" << total_admitted.load() << " B+r*T=" << bound;
}

TEST(GcraTest, AvailableNeverDecreasesWithTimeAlone) {
    rl::FakeClock clock;
    rl::Gcra gcra{10.0, 5.0, clock};

    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(gcra.try_acquire(1.0));
    }

    const double after_drain = gcra.available();
    EXPECT_NEAR(after_drain, 0.0, 1e-6);

    clock.advance(500ms);
    const double after_500ms = gcra.available();
    EXPECT_GE(after_500ms, after_drain);
    EXPECT_LE(after_500ms, 10.0 + 1e-6);

    clock.advance(500ms);
    const double after_1s = gcra.available();
    EXPECT_GE(after_1s, after_500ms);
    EXPECT_LE(after_1s, 10.0 + 1e-6);
}

// High-rate contention check: a backward time step in vstart would violate B + r*T.
TEST(GcraTest, TimeMonotonicUnderContention) {
    rl::SteadyClock clock;
    const double B = 1000.0;
    const double r = 50000.0;
    rl::Gcra gcra{B, r, clock};

    const int num_threads    = 8;
    const auto test_duration = 100ms;

    std::atomic<long> total_admitted{0};
    const auto t0 = clock.now();

    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (int i = 0; i < num_threads; ++i) {
        threads.emplace_back([&] {
            while (std::chrono::steady_clock::now() - t0 < test_duration) {
                if (gcra.try_acquire(1.0)) {
                    total_admitted.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    const double T     = std::chrono::duration<double>(clock.now() - t0).count();
    const double bound = B + r * T;
    EXPECT_LE(static_cast<double>(total_admitted.load()), bound + 1.0)
        << "total_admitted=" << total_admitted.load()
        << " B+r*T=" << bound
        << " — a bound violation implies a backward-time or logic error.";
}
