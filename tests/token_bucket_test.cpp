#include <rl/clock.hpp>
#include <rl/token_bucket.hpp>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace std::chrono_literals;

TEST(TokenBucketTest, StartsFull) {
    rl::FakeClock clock;
    rl::TokenBucket tb{10.0, 1.0, clock};
    EXPECT_DOUBLE_EQ(tb.available(), 10.0);
}

TEST(TokenBucketTest, RefillsAtRate) {
    rl::FakeClock clock;
    const double capacity = 10.0;
    const double rate = 5.0;
    rl::TokenBucket tb{capacity, rate, clock};

    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(tb.try_acquire(1.0));
    }
    EXPECT_DOUBLE_EQ(tb.available(), 0.0);

    // available() doesn't refill; acquire 1 token to force lazy refill first.
    clock.advance(1s);
    ASSERT_TRUE(tb.try_acquire(1.0));
    EXPECT_DOUBLE_EQ(tb.available(), 4.0);
}

TEST(TokenBucketTest, CapacityClampAfterLongIdle) {
    rl::FakeClock clock;
    const double capacity = 5.0;
    const double rate = 2.0;
    rl::TokenBucket tb{capacity, rate, clock};

    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(tb.try_acquire(1.0));
    }

    // 10s at 2/s would yield 20 tokens if capacity wasn't clamped.
    clock.advance(10s);
    EXPECT_LE(tb.available(), capacity);

    EXPECT_TRUE(tb.try_acquire(capacity));
    EXPECT_DOUBLE_EQ(tb.available(), 0.0);
}

TEST(TokenBucketTest, RejectionConsumesNothing) {
    rl::FakeClock clock;
    rl::TokenBucket tb{3.0, 1.0, clock};

    ASSERT_TRUE(tb.try_acquire(2.0));
    const double before = tb.available();

    EXPECT_FALSE(tb.try_acquire(5.0));
    EXPECT_DOUBLE_EQ(tb.available(), before);
}

TEST(TokenBucketTest, InvalidConfigThrows) {
    rl::FakeClock clock;

    EXPECT_THROW(rl::TokenBucket(0.0, 1.0, clock), std::invalid_argument);
    EXPECT_THROW(rl::TokenBucket(-1.0, 1.0, clock), std::invalid_argument);
    EXPECT_THROW(rl::TokenBucket(1.0, 0.0, clock), std::invalid_argument);
    EXPECT_THROW(rl::TokenBucket(1.0, -1.0, clock), std::invalid_argument);
    EXPECT_THROW(
        rl::TokenBucket(std::numeric_limits<double>::quiet_NaN(), 1.0, clock),
        std::invalid_argument);
    EXPECT_THROW(
        rl::TokenBucket(1.0, std::numeric_limits<double>::quiet_NaN(), clock),
        std::invalid_argument);
}

// Property check: total admissions never exceed B + r*T across simulated steps.
TEST(TokenBucketTest, AdmissionsBoundedByBurstPlusRateTimeT) {
    rl::FakeClock clock;
    const double B = 5.0;
    const double r = 2.0;
    rl::TokenBucket tb{B, r, clock};

    const auto t0 = clock.now();
    double total_admitted = 0.0;

    for (int step = 0; step < 100; ++step) {
        clock.advance(100ms);
        if (tb.try_acquire(1.0)) {
            ++total_admitted;
        }
        const double T =
            std::chrono::duration<double>(clock.now() - t0).count();
        const double bound = B + r * T;
        EXPECT_LE(total_admitted, bound)
            << "Invariant violated at step " << step
            << ": admitted=" << total_admitted << " bound=" << bound;
    }
}

// Exercises mutex safety under TSan while checking the B + r*T bound on real time.
TEST(TokenBucketTest, MultiThreadAdmissionBoundRealClock) {
    rl::SteadyClock clock;
    const double B = 20.0;
    const double r = 100.0;
    rl::TokenBucket tb{B, r, clock};

    const int num_threads = 8;
    const auto test_duration = 200ms;

    std::atomic<long> total_admitted{0};
    const auto t0 = clock.now();

    std::vector<std::thread> threads;
    threads.reserve(num_threads);

    for (int i = 0; i < num_threads; ++i) {
        threads.emplace_back([&] {
            while (std::chrono::steady_clock::now() - t0 < test_duration) {
                if (tb.try_acquire(1.0)) {
                    total_admitted.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    const double T = std::chrono::duration<double>(clock.now() - t0).count();
    const double bound = B + r * T;
    // +1.0 covers clock sampling skew between threads and the final now() read.
    EXPECT_LE(static_cast<double>(total_admitted.load()), bound + 1.0)
        << "total_admitted=" << total_admitted.load()
        << " B+r*T=" << bound;
}
