#pragma once

// Envoy RLS v3 gRPC handler wrapping IRateLimitStore + RuleRegistry.
// Enforces bounded in-flight concurrency (load shedding), deadline checks,
// and an exception-free boundary for gRPC threads.

#include "limit_config.hpp"

#include <envoy/service/ratelimit/v3/rls.grpc.pb.h>
#include <rl/store.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>

namespace rl {

struct RlsServiceConfig {
  // Max concurrent ShouldRateLimit RPCs allowed before shedding with
  // RESOURCE_EXHAUSTED (must be > 0).
  int64_t max_inflight_requests = 64;

  // Minimum RPC deadline headroom required before issuing a Redis call.
  // Prevents starting an ambiguous store write when the RPC is about to expire.
  std::chrono::milliseconds min_redis_budget = std::chrono::milliseconds{2};
};

class RlsServiceImpl final
    : public envoy::service::ratelimit::v3::RateLimitService::Service {
public:
  RlsServiceImpl(IRateLimitStore &store, const RuleRegistry &rules,
                 RlsServiceConfig cfg = {});

  grpc::Status ShouldRateLimit(
      grpc::ServerContext *context,
      const envoy::service::ratelimit::v3::RateLimitRequest *request,
      envoy::service::ratelimit::v3::RateLimitResponse *response) override;

  [[nodiscard]] int64_t inflight() const noexcept {
    return inflight_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] const RlsServiceConfig &config() const noexcept { return cfg_; }

private:
  IRateLimitStore &store_;
  const RuleRegistry &rules_;
  RlsServiceConfig cfg_;
  std::atomic<int64_t> inflight_{0};
};

} // namespace rl
