#include "rls_service.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace rl {

namespace {

using envoy::service::ratelimit::v3::RateLimitResponse;

// Reserves one in-flight slot on entry and releases it on scope exit.
class InflightGuard {
public:
  InflightGuard(std::atomic<int64_t> &counter, int64_t limit) noexcept
      : counter_{counter}, acquired_{false} {
    // acq_rel pairs admission counting with surrounding RPC execution.
    const int64_t current = counter_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (current <= limit) {
      acquired_ = true;
    } else {
      counter_.fetch_sub(1, std::memory_order_acq_rel);
    }
  }

  ~InflightGuard() {
    if (acquired_) {
      counter_.fetch_sub(1, std::memory_order_acq_rel);
    }
  }

  InflightGuard(const InflightGuard &) = delete;
  InflightGuard &operator=(const InflightGuard &) = delete;

  [[nodiscard]] bool acquired() const noexcept { return acquired_; }

private:
  std::atomic<int64_t> &counter_;
  bool acquired_;
};

RateLimitResponse::RateLimit::Unit
rate_unit_for_rule(const LimitRule &rule) noexcept {
  if (rule.base_config.algorithm == Algorithm::token_bucket) {
    return RateLimitResponse::RateLimit::SECOND;
  }
  const int64_t window_ms = static_cast<int64_t>(rule.base_config.rate_or_window);
  switch (window_ms) {
  case 1'000:
    return RateLimitResponse::RateLimit::SECOND;
  case 60'000:
    return RateLimitResponse::RateLimit::MINUTE;
  case 3'600'000:
    return RateLimitResponse::RateLimit::HOUR;
  case 86'400'000:
    return RateLimitResponse::RateLimit::DAY;
  default:
    return RateLimitResponse::RateLimit::UNKNOWN;
  }
}

uint32_t clamp_u32(int64_t value) noexcept {
  if (value <= 0) {
    return 0U;
  }
  const int64_t max_u32 =
      static_cast<int64_t>(std::numeric_limits<uint32_t>::max());
  return static_cast<uint32_t>(std::min(value, max_u32));
}

grpc::Status map_store_error(const StoreError &err) {
  switch (err.kind) {
  case StoreErrorKind::timeout:
    return {grpc::StatusCode::DEADLINE_EXCEEDED, err.message};
  case StoreErrorKind::pool_exhausted:
    return {grpc::StatusCode::RESOURCE_EXHAUSTED, err.message};
  case StoreErrorKind::connect:
  case StoreErrorKind::other:
    return {grpc::StatusCode::UNAVAILABLE, err.message};
  case StoreErrorKind::script:
    return {grpc::StatusCode::INTERNAL, err.message};
  }
  return {grpc::StatusCode::UNAVAILABLE, err.message};
}

grpc::Status
check_rpc_deadline(const grpc::ServerContext &context,
                   std::chrono::milliseconds min_redis_budget) {
  if (context.IsCancelled()) {
    return {grpc::StatusCode::CANCELLED, "request cancelled by caller"};
  }

  // gRPC ServerContext::deadline() returns std::chrono::system_clock::time_point.
  // Used solely at the RPC edge to enforce deadline nesting (rules.md §3/§5).
  const auto deadline = context.deadline();
  if (deadline == std::chrono::system_clock::time_point::max()) {
    return grpc::Status::OK;
  }

  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::system_clock::now());
  if (remaining <= std::chrono::milliseconds::zero() ||
      remaining < min_redis_budget) {
    return {grpc::StatusCode::DEADLINE_EXCEEDED,
            "insufficient RPC deadline remaining for store evaluation"};
  }
  return grpc::Status::OK;
}

} // namespace

RlsServiceImpl::RlsServiceImpl(IRateLimitStore &store, const RuleRegistry &rules,
                               RlsServiceConfig cfg)
    : store_{store}, rules_{rules}, cfg_{cfg} {
  if (cfg_.max_inflight_requests <= 0) {
    throw std::invalid_argument{
        "RlsServiceImpl: max_inflight_requests must be > 0"};
  }
  if (cfg_.min_redis_budget < std::chrono::milliseconds::zero()) {
    throw std::invalid_argument{
        "RlsServiceImpl: min_redis_budget must be >= 0ms"};
  }
}

grpc::Status RlsServiceImpl::ShouldRateLimit(
    grpc::ServerContext *context,
    const envoy::service::ratelimit::v3::RateLimitRequest *request,
    envoy::service::ratelimit::v3::RateLimitResponse *response) {
  if (context == nullptr || request == nullptr || response == nullptr) {
    return {grpc::StatusCode::INVALID_ARGUMENT,
            "context, request, and response must not be null"};
  }

  try {
    InflightGuard guard{inflight_, cfg_.max_inflight_requests};
    if (!guard.acquired()) {
      return {grpc::StatusCode::RESOURCE_EXHAUSTED,
              "in-flight request limit exceeded"};
    }

    if (request->domain().empty() || request->descriptors_size() == 0) {
      return {grpc::StatusCode::INVALID_ARGUMENT,
              "domain and descriptors must not be empty"};
    }

    // Validate all descriptors and costs upfront so a malformed later entry
    // cannot consume tokens on an earlier descriptor.
    struct EvaluatedDescriptor {
      std::vector<DescriptorEntry> entries;
      double cost;
    };
    std::vector<EvaluatedDescriptor> parsed;
    parsed.reserve(static_cast<std::size_t>(request->descriptors_size()));

    const double default_cost =
        (request->hits_addend() == 0)
            ? 1.0
            : static_cast<double>(request->hits_addend());

    for (const auto &proto_desc : request->descriptors()) {
      if (proto_desc.entries_size() == 0) {
        return {grpc::StatusCode::INVALID_ARGUMENT,
                "each descriptor must contain at least one entry"};
      }
      double cost = default_cost;
      if (proto_desc.has_hits_addend()) {
        if (proto_desc.hits_addend().value() == 0) {
          return {grpc::StatusCode::INVALID_ARGUMENT,
                  "descriptor hits_addend must be > 0 when explicitly set"};
        }
        cost = static_cast<double>(proto_desc.hits_addend().value());
      }

      std::vector<DescriptorEntry> entries;
      entries.reserve(static_cast<std::size_t>(proto_desc.entries_size()));
      for (const auto &e : proto_desc.entries()) {
        if (e.key().empty() || e.value().empty()) {
          return {grpc::StatusCode::INVALID_ARGUMENT,
                  "descriptor entry key and value must not be empty"};
        }
        entries.push_back(DescriptorEntry{e.key(), e.value()});
      }
      parsed.push_back(EvaluatedDescriptor{std::move(entries), cost});
    }

    if (auto deadline_status =
            check_rpc_deadline(*context, cfg_.min_redis_budget);
        !deadline_status.ok()) {
      return deadline_status;
    }

    response->Clear();
    RateLimitResponse::Code overall = RateLimitResponse::OK;

    for (const auto &item : parsed) {
      if (auto deadline_status =
              check_rpc_deadline(*context, cfg_.min_redis_budget);
          !deadline_status.ok()) {
        return deadline_status;
      }

      auto *status = response->add_statuses();
      const auto matched = rules_.lookup(request->domain(), item.entries);
      if (!matched.has_value()) {
        status->set_code(RateLimitResponse::OK);
        continue;
      }

      LimitConfig acquire_cfg = matched->rule->base_config;
      acquire_cfg.cost = item.cost;

      const auto decision = store_.acquire(matched->redis_key, acquire_cfg);
      if (!decision.has_value()) {
        return map_store_error(decision.error());
      }

      status->set_code(decision->allowed ? RateLimitResponse::OK
                                         : RateLimitResponse::OVER_LIMIT);
      if (!decision->allowed) {
        overall = RateLimitResponse::OVER_LIMIT;
      }

      auto *limit = status->mutable_current_limit();
      limit->set_name(matched->rule->name);
      limit->set_requests_per_unit(
          clamp_u32(static_cast<int64_t>(matched->rule->base_config.capacity)));
      limit->set_unit(rate_unit_for_rule(*matched->rule));

      status->set_limit_remaining(clamp_u32(decision->remaining));
      if (!decision->allowed && decision->retry_after_ms > 0) {
        auto *dur = status->mutable_duration_until_reset();
        dur->set_seconds(decision->retry_after_ms / 1000);
        dur->set_nanos(static_cast<int32_t>(
            (decision->retry_after_ms % 1000) * 1'000'000));
      }
    }

    response->set_overall_code(overall);
    return grpc::Status::OK;
  } catch (const std::exception &e) {
    return {grpc::StatusCode::INTERNAL,
            std::string{"internal error: "} + e.what()};
  } catch (...) {
    return {grpc::StatusCode::INTERNAL, "unknown internal error"};
  }
}

} // namespace rl
