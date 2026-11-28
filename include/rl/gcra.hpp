#pragma once

// Lock-free GCRA using a single atomic 64-bit Theoretical Arrival Time (TAT).
// Avoids two-field atomic races while keeping the B + r*T bound (see ADR-4).

#include <rl/clock.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace rl {

class Gcra {
public:
  // Starts with full burst allowance; rejects non-positive or non-finite inputs.
  Gcra(double capacity, double rate_per_sec, Clock &clock)
      : burst_ns_{to_ns(capacity / rate_per_sec)},
        emit_ns_{to_ns(1.0 / rate_per_sec)},
        clock_{clock} {
    if (!(capacity > 0.0) || !std::isfinite(capacity)) {
      throw std::invalid_argument("Gcra: capacity must be finite and > 0");
    }
    if (!(rate_per_sec > 0.0) || !std::isfinite(rate_per_sec)) {
      throw std::invalid_argument("Gcra: rate must be finite and > 0");
    }
    // Offset TAT by burst_ns_ so full burst capacity is available immediately.
    // Single-threaded construction makes relaxed ordering sufficient.
    tat_.store(now_ns() - burst_ns_, std::memory_order_relaxed);
  }

  // Lock-free CAS admission check; leaves tat_ untouched on rejection.
  [[nodiscard]] bool try_acquire(double cost = 1.0) {
    const int64_t cost_ns =
        static_cast<int64_t>(cost * static_cast<double>(emit_ns_));

    // Acquire pairs with prior release CAS writes so we observe the latest TAT.
    int64_t tat = tat_.load(std::memory_order_acquire);

    while (true) {
      // Re-sample now() on each retry so contention never uses a stale clock read.
      const int64_t now = now_ns();

      // Floor virtual start at now when TAT sits in the past.
      const int64_t vstart = std::max(tat, now);
      const int64_t new_tat = vstart + cost_ns;

      if (new_tat - now > burst_ns_) {
        return false;
      }

      // Release publishes new_tat; relaxed failure load refreshes local tat for retry.
      if (tat_.compare_exchange_weak(tat, new_tat, std::memory_order_release,
                                     std::memory_order_relaxed)) {
        return true;
      }
    }
  }

  // Approximate remaining tokens from burst slack for metrics and tests.
  [[nodiscard]] double available() const {
    const int64_t now = now_ns();
    // Relaxed is enough for an uncoordinated diagnostic snapshot.
    const int64_t tat = tat_.load(std::memory_order_relaxed);
    const int64_t vstart = std::max(tat, now);
    const int64_t slack = burst_ns_ - (vstart - now);
    if (slack <= 0)
      return 0.0;
    return static_cast<double>(slack) / static_cast<double>(emit_ns_);
  }

  [[nodiscard]] static bool atomic_is_lock_free() noexcept {
    return std::atomic<int64_t>{}.is_lock_free();
  }

private:
  static int64_t to_ns(double seconds) noexcept {
    return static_cast<int64_t>(seconds * 1.0e9);
  }

  int64_t now_ns() const {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            clock_.now().time_since_epoch())
            .count());
  }

  const int64_t burst_ns_;
  const int64_t emit_ns_;
  std::atomic<int64_t> tat_;
  Clock &clock_;
};

} // namespace rl
