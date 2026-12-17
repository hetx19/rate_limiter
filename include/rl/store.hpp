#pragma once

// Public storage abstraction for the rate-limit service.
// Callers (rls_service, degradation controller) depend only on this header.
// Redis-specific types and hiredis are confined to src/redis_store.cpp.

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace rl {

// Algorithm variants that can be selected per rate-limit key.
enum class Algorithm { token_bucket, sliding_window_counter };

// Parameters passed to the store for each acquire() call.
struct LimitConfig {
  Algorithm algorithm;
  double capacity;       // token_bucket: burst capacity; swc: request limit
  double rate_or_window; // token_bucket: tokens/sec; swc: window duration in ms
  double cost;           // tokens consumed (or requests counted) by this call
  int64_t ttl_ms;        // Redis key TTL; must exceed refill period with margin
};

// Decision returned by a successful acquire() call.
// Fields mirror the Lua script return array {allowed, remaining,
// retry_after_ms}.
struct Decision {
  bool allowed;           // true -> admit the request
  int64_t remaining;      // tokens/slots left after this decision
  int64_t retry_after_ms; // ms until retry likely succeeds (0 when allowed)
};

// Typed error categories for all storage failures.
// Each category has a distinct counter in the metrics layer (Phase 6).
enum class StoreErrorKind {
  timeout,        // socket command or connect deadline exceeded
  connect,        // could not establish a Redis connection
  pool_exhausted, // no connection became available within wait_timeout
  script,         // Lua script loading or execution error (not NOSCRIPT)
  other           // unexpected or unclassified failure
};

// Stable label string for metrics and diagnostics.
[[nodiscard]] constexpr std::string_view
to_string(StoreErrorKind kind) noexcept {
  switch (kind) {
  case StoreErrorKind::timeout:
    return "timeout";
  case StoreErrorKind::connect:
    return "connect";
  case StoreErrorKind::pool_exhausted:
    return "pool_exhausted";
  case StoreErrorKind::script:
    return "script";
  case StoreErrorKind::other:
    return "other";
  }
  return "other";
}

struct StoreError {
  StoreErrorKind kind;
  std::string message; // diagnostic text; must not expose credentials
};

// Storage interface that rate-limit handlers call.
// Implementations: RedisStore (Phase 4), LocalStore (Phase 8 fallback).
class IRateLimitStore {
public:
  virtual ~IRateLimitStore() = default;

  // Evaluates the rate-limit script atomically for `key`.
  // Timeouts are ambiguous (the script may still have run), so callers must not
  // retry failed calls; only internal NOSCRIPT recovery retries safely.
  [[nodiscard]] virtual std::expected<Decision, StoreError>
  acquire(std::string_view key, const LimitConfig &cfg) = 0;
};

} // namespace rl
