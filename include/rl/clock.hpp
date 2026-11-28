#pragma once

// Monotonic clock interface so limiters can be tested deterministically.

#include <chrono>
#include <memory>

namespace rl {

// Time source interface injected into rate limiters.
class Clock {
public:
    using time_point = std::chrono::steady_clock::time_point;
    using duration   = std::chrono::steady_clock::duration;

    virtual ~Clock() = default;

    [[nodiscard]] virtual time_point now() const = 0;
};

// Production clock wrapping std::chrono::steady_clock.
class SteadyClock final : public Clock {
public:
    [[nodiscard]] time_point now() const override {
        return std::chrono::steady_clock::now();
    }
};

// Test clock whose copies share one timeline so callers stay in sync.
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

    void advance(duration d) {
        *now_ += d;
    }

    void set(time_point tp) {
        *now_ = tp;
    }

private:
    std::shared_ptr<time_point> now_;
};

}  // namespace rl
