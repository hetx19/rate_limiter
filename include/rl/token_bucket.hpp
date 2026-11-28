#pragma once

// Mutex-guarded token bucket with lazy refill (reference implementation).
// Enforces an admission bound of B + r*T over any interval T (see ADR-4).

#include <rl/clock.hpp>

#include <cmath>
#include <mutex>
#include <stdexcept>

namespace rl {

class TokenBucket {
public:
    // Starts full; throws std::invalid_argument on non-positive or non-finite inputs.
    TokenBucket(double capacity, double rate_per_sec, Clock& clock)
        : capacity_{capacity}
        , rate_{rate_per_sec}
        , tokens_{capacity}
        , last_{clock.now()}
        , clock_{clock}
    {
        if (!(capacity > 0.0) || !std::isfinite(capacity)) {
            throw std::invalid_argument("TokenBucket: capacity must be finite and > 0");
        }
        if (!(rate_per_sec > 0.0) || !std::isfinite(rate_per_sec)) {
            throw std::invalid_argument("TokenBucket: rate must be finite and > 0");
        }
    }

    // Refill and deduct inside one lock so concurrent callers never compute
    // overlapping refills from a stale timestamp.
    [[nodiscard]] bool try_acquire(double cost = 1.0) {
        std::lock_guard<std::mutex> lk{mutex_};

        // Lazy refill avoids a background timer thread and extra wakeup paths.
        const Clock::time_point now = clock_.now();
        const double elapsed_sec =
            std::chrono::duration<double>(now - last_).count();
        // Clamp to capacity so long idle periods cannot build a super-burst.
        tokens_ = std::min(capacity_, tokens_ + elapsed_sec * rate_);
        last_ = now;

        if (tokens_ < cost) {
            return false;
        }
        tokens_ -= cost;
        return true;
    }

    // Instantaneous token snapshot (no refill) for tests and metrics, not gating.
    [[nodiscard]] double available() const {
        std::lock_guard<std::mutex> lk{mutex_};
        return tokens_;
    }

private:
    const double capacity_;
    const double rate_;

    mutable std::mutex mutex_;
    double tokens_;           // guarded by mutex_
    Clock::time_point last_;  // guarded by mutex_
    Clock& clock_;
};

}  // namespace rl
