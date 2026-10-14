#pragma once

// Injectable monotonic clock interface for rate limiters.
// Enables deterministic unit testing without thread sleeps.

#include <chrono>
#include <memory>

namespace rl {

// Abstract base clock injected into limiters to allow swapping in test clocks.
class Clock {
public:
    using time_point = std::chrono::steady_clock::time_point;
    using duration   = std::chrono::steady_clock::duration;

    virtual ~Clock() = default;

    [[nodiscard]] virtual time_point now() const = 0;
};

// Production clock implementation wrapping std::chrono::steady_clock.
class SteadyClock final : public Clock {
public:
    [[nodiscard]] time_point now() const override {
        return std::chrono::steady_clock::now();
    }
};

// Test clock whose copies share a timeline via shared_ptr for thread sync.
class FakeClock final : public Clock {
public:
    FakeClock()
        : now_{std::make_shared<time_point>(time_point{})} {}

    FakeClock(const FakeClock&) = default;
    FakeClock& operator=(const FakeClock&) = default;
    FakeClock(FakeClock&&) = default;
    FakeClock& operator=(FakeClock&&) = default;

    [[nodiscard]] time_point now() const override {
        return *now_;
    }

    // Advances the shared timeline forward by duration d.
    void advance(duration d) {
        *now_ += d;
    }

    // Sets the shared timeline directly to a given timestamp.
    void set(time_point tp) {
        *now_ = tp;
    }

private:
    std::shared_ptr<time_point> now_;
};

}  // namespace rl


