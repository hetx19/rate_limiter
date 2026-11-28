#pragma once

// Sliding-window limiters: exact log, weighted counter approximation,
// and a fixed-window baseline for boundary-burst tests (see docs/algorithms.md).

#include <rl/clock.hpp>

#include <chrono>
#include <cstddef>
#include <deque>
#include <mutex>
#include <stdexcept>

namespace rl {

// Exact sliding window using an ordered deque of timestamps; O(limit) memory.
class SlidingWindowLog {
public:
  SlidingWindowLog(std::size_t limit, Clock::duration window, Clock &clock)
      : limit_{limit}, window_{window}, clock_{clock} {
    if (limit == 0) {
      throw std::invalid_argument("SlidingWindowLog: limit must be > 0");
    }
    if (window <= Clock::duration::zero()) {
      throw std::invalid_argument("SlidingWindowLog: window must be positive");
    }
  }

  [[nodiscard]] bool try_acquire() {
    std::lock_guard<std::mutex> lk{mutex_};
    const Clock::time_point now = clock_.now();
    evict(now);
    if (log_.size() >= limit_) {
      return false;
    }
    log_.push_back(now);
    return true;
  }

  // Diagnostic count without proactive eviction; may over-count between acquires.
  [[nodiscard]] std::size_t count() const {
    std::lock_guard<std::mutex> lk{mutex_};
    return log_.size();
  }

private:
  // Keep entries at exactly now - window (closed interval [now - W, now]).
  void evict(Clock::time_point now) {
    const Clock::time_point cutoff = now - window_;
    while (!log_.empty() && log_.front() < cutoff) {
      log_.pop_front();
    }
  }

  const std::size_t limit_;
  const Clock::duration window_;
  Clock &clock_;

  mutable std::mutex mutex_;
  std::deque<Clock::time_point> log_;  // guarded by mutex_
};

// O(1)-memory approximate sliding window interpolating two adjacent fixed buckets.
// Assumes uniform prior-window traffic; error is bounded by limit (see docs/algorithms.md).
class SlidingWindowCounter {
public:
  SlidingWindowCounter(std::size_t limit, Clock::duration window, Clock &clock)
      : limit_{limit}, window_{window},
        window_ns_{static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(window)
                .count())},
        clock_{clock}, window_start_{clock.now()} {
    if (limit == 0) {
      throw std::invalid_argument("SlidingWindowCounter: limit must be > 0");
    }
    if (window <= Clock::duration::zero()) {
      throw std::invalid_argument(
          "SlidingWindowCounter: window must be positive");
    }
  }

  [[nodiscard]] bool try_acquire() {
    std::lock_guard<std::mutex> lk{mutex_};
    const Clock::time_point now = clock_.now();
    roll(now);

    // Weight the prior window by the overlap remaining in [now - W, now].
    const double elapsed_ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now -
                                                             window_start_)
            .count());
    const double weight = 1.0 - elapsed_ns / window_ns_;
    const double estimate =
        static_cast<double>(prev_count_) * (weight < 0.0 ? 0.0 : weight) +
        static_cast<double>(curr_count_);

    if (estimate >= static_cast<double>(limit_)) {
      return false;
    }
    ++curr_count_;
    return true;
  }

private:
  void roll(Clock::time_point now) {
    const auto elapsed = now - window_start_;
    if (elapsed >= window_ * 2) {
      // Both buckets expired; reset state cleanly.
      prev_count_ = 0;
      curr_count_ = 0;
      window_start_ = now;
    } else if (elapsed >= window_) {
      // Shift current bucket into previous and advance one window.
      prev_count_ = curr_count_;
      curr_count_ = 0;
      window_start_ += window_;
    }
  }

  const std::size_t limit_;
  const Clock::duration window_;
  const double window_ns_;

  Clock &clock_;

  mutable std::mutex mutex_;
  std::size_t prev_count_{0};       // guarded by mutex_
  std::size_t curr_count_{0};       // guarded by mutex_
  Clock::time_point window_start_;  // guarded by mutex_
};

// Fixed-window baseline for boundary-burst tests only (allows 2x bursts across edges).
// See docs/algorithms.md §2.4 for why production paths avoid it.
class FixedWindow {
public:
  FixedWindow(std::size_t limit, Clock::duration window, Clock &clock)
      : limit_{limit}, window_{window}, clock_{clock},
        window_start_{clock.now()} {
    if (limit == 0) {
      throw std::invalid_argument("FixedWindow: limit must be > 0");
    }
    if (window <= Clock::duration::zero()) {
      throw std::invalid_argument("FixedWindow: window must be positive");
    }
  }

  [[nodiscard]] bool try_acquire() {
    std::lock_guard<std::mutex> lk{mutex_};
    const Clock::time_point now = clock_.now();
    if (now - window_start_ >= window_) {
      count_ = 0;
      window_start_ = now;
    }
    if (count_ >= limit_) {
      return false;
    }
    ++count_;
    return true;
  }

private:
  const std::size_t limit_;
  const Clock::duration window_;
  Clock &clock_;

  mutable std::mutex mutex_;
  std::size_t count_{0};            // guarded by mutex_
  Clock::time_point window_start_;  // guarded by mutex_
};

} // namespace rl
