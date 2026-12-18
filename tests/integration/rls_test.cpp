// In-process gRPC server + real RateLimitService::Stub contract tests.
// Uses a fake IRateLimitStore so gRPC status mapping, hits_addend, deadlines,
// and in-flight load shedding run deterministically without external Redis.

#include "limit_config.hpp"
#include "rls_service.hpp"

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace rl;
using namespace std::chrono_literals;
using envoy::service::ratelimit::v3::RateLimitRequest;
using envoy::service::ratelimit::v3::RateLimitResponse;
using envoy::service::ratelimit::v3::RateLimitService;

namespace {

struct RecordedCall {
  std::string key;
  LimitConfig cfg;
};

class FakeRateLimitStore final : public IRateLimitStore {
public:
  using HandlerFn =
      std::function<std::expected<Decision, StoreError>(std::string_view,
                                                        const LimitConfig &)>;

  void set_handler(HandlerFn fn) {
    std::lock_guard<std::mutex> lk{mu_};
    handler_ = std::move(fn);
  }

  std::expected<Decision, StoreError> acquire(std::string_view key,
                                              const LimitConfig &cfg) override {
    HandlerFn fn;
    {
      std::lock_guard<std::mutex> lk{mu_};
      calls_.push_back(RecordedCall{std::string{key}, cfg});
      fn = handler_;
    }
    if (fn) {
      return fn(key, cfg);
    }
    return Decision{.allowed = true, .remaining = 9, .retry_after_ms = 0};
  }

  [[nodiscard]] std::vector<RecordedCall> calls() const {
    std::lock_guard<std::mutex> lk{mu_};
    return calls_;
  }

private:
  mutable std::mutex mu_;
  HandlerFn handler_;
  std::vector<RecordedCall> calls_;
};

RuleRegistry make_test_registry() {
  return RuleRegistry::from_string(R"({
    "rules": [
      {
        "name": "acme_search",
        "domain": "api",
        "descriptors": [
          {"key": "tenant", "value": "acme"},
          {"key": "route", "value": "/v1/search"}
        ],
        "algorithm": "token_bucket",
        "capacity": 5,
        "rate_or_window": 2,
        "ttl_ms": 30000,
        "failure_policy": "LOCAL_BOUNDED"
      },
      {
        "name": "auth_login",
        "domain": "api",
        "descriptors": [
          {"key": "tenant", "value": "*"},
          {"key": "route", "value": "/login"}
        ],
        "algorithm": "sliding_window_counter",
        "capacity": 3,
        "rate_or_window": 60000,
        "ttl_ms": 120000,
        "failure_policy": "FAIL_CLOSED"
      }
    ]
  })");
}

class InProcessRlsHarness {
public:
  InProcessRlsHarness(FakeRateLimitStore &store, const RuleRegistry &rules,
                      RlsServiceConfig cfg = {})
      : service_{store, rules, cfg} {
    grpc::ServerBuilder builder;
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
    if (!server_) {
      throw std::runtime_error("failed to start in-process gRPC server");
    }
    channel_ = server_->InProcessChannel(grpc::ChannelArguments{});
    stub_ = RateLimitService::NewStub(channel_);
  }

  ~InProcessRlsHarness() {
    if (server_) {
      server_->Shutdown();
      server_->Wait();
    }
  }

  RateLimitService::Stub &stub() { return *stub_; }
  RlsServiceImpl &service() { return service_; }

private:
  RlsServiceImpl service_;
  std::unique_ptr<grpc::Server> server_;
  std::shared_ptr<grpc::Channel> channel_;
  std::unique_ptr<RateLimitService::Stub> stub_;
};

void add_descriptor(RateLimitRequest &req, std::string_view tenant,
                    std::string_view route) {
  auto *desc = req.add_descriptors();
  auto *e1 = desc->add_entries();
  e1->set_key("tenant");
  e1->set_value(std::string{tenant});
  auto *e2 = desc->add_entries();
  e2->set_key("route");
  e2->set_value(std::string{route});
}

} // namespace

TEST(RlsServiceTest, AllowedAndOverLimitDecisionsMapCorrectly) {
  FakeRateLimitStore store;
  const auto rules = make_test_registry();
  InProcessRlsHarness harness{store, rules};

  std::atomic<int> call_num{0};
  store.set_handler(
      [&](std::string_view, const LimitConfig &) -> std::expected<Decision, StoreError> {
        const int n = call_num.fetch_add(1, std::memory_order_relaxed);
        if (n == 0) {
          return Decision{.allowed = true, .remaining = 4, .retry_after_ms = 0};
        }
        return Decision{
            .allowed = false, .remaining = 0, .retry_after_ms = 1250};
      });

  {
    RateLimitRequest req;
    req.set_domain("api");
    add_descriptor(req, "acme", "/v1/search");

    RateLimitResponse resp;
    grpc::ClientContext ctx;
    const auto status = harness.stub().ShouldRateLimit(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
    EXPECT_EQ(resp.overall_code(), RateLimitResponse::OK);
    ASSERT_EQ(resp.statuses_size(), 1);
    EXPECT_EQ(resp.statuses(0).code(), RateLimitResponse::OK);
    EXPECT_EQ(resp.statuses(0).limit_remaining(), 4u);
    EXPECT_EQ(resp.statuses(0).current_limit().name(), "acme_search");
    EXPECT_EQ(resp.statuses(0).current_limit().requests_per_unit(), 5u);
    EXPECT_EQ(resp.statuses(0).current_limit().unit(),
              RateLimitResponse::RateLimit::SECOND);
    EXPECT_FALSE(resp.statuses(0).has_duration_until_reset());
  }

  {
    RateLimitRequest req;
    req.set_domain("api");
    add_descriptor(req, "acme", "/v1/search");

    RateLimitResponse resp;
    grpc::ClientContext ctx;
    const auto status = harness.stub().ShouldRateLimit(&ctx, req, &resp);
    ASSERT_TRUE(status.ok()) << status.error_message();
    EXPECT_EQ(resp.overall_code(), RateLimitResponse::OVER_LIMIT);
    ASSERT_EQ(resp.statuses_size(), 1);
    EXPECT_EQ(resp.statuses(0).code(), RateLimitResponse::OVER_LIMIT);
    EXPECT_EQ(resp.statuses(0).limit_remaining(), 0u);
    ASSERT_TRUE(resp.statuses(0).has_duration_until_reset());
    EXPECT_EQ(resp.statuses(0).duration_until_reset().seconds(), 1);
    EXPECT_EQ(resp.statuses(0).duration_until_reset().nanos(), 250'000'000);
  }
}

TEST(RlsServiceTest, HonorsRequestAndDescriptorHitsAddend) {
  FakeRateLimitStore store;
  const auto rules = make_test_registry();
  InProcessRlsHarness harness{store, rules};

  // Case 1: hits_addend == 0 defaults to 1.
  {
    RateLimitRequest req;
    req.set_domain("api");
    add_descriptor(req, "acme", "/v1/search");
    RateLimitResponse resp;
    grpc::ClientContext ctx;
    ASSERT_TRUE(harness.stub().ShouldRateLimit(&ctx, req, &resp).ok());
  }

  // Case 2: request.hits_addend == 3, second descriptor overrides to 5.
  {
    RateLimitRequest req;
    req.set_domain("api");
    req.set_hits_addend(3);
    add_descriptor(req, "acme", "/v1/search");
    add_descriptor(req, "globex", "/login");
    req.mutable_descriptors(1)->mutable_hits_addend()->set_value(5);

    RateLimitResponse resp;
    grpc::ClientContext ctx;
    ASSERT_TRUE(harness.stub().ShouldRateLimit(&ctx, req, &resp).ok());
    EXPECT_EQ(resp.statuses_size(), 2);
    EXPECT_EQ(resp.statuses(1).current_limit().unit(),
              RateLimitResponse::RateLimit::MINUTE);
  }

  const auto calls = store.calls();
  ASSERT_EQ(calls.size(), 3u);
  EXPECT_DOUBLE_EQ(calls[0].cfg.cost, 1.0);
  EXPECT_DOUBLE_EQ(calls[1].cfg.cost, 3.0);
  EXPECT_DOUBLE_EQ(calls[2].cfg.cost, 5.0);
  EXPECT_EQ(calls[2].key,
            "rl:{globex}:swc:api/tenant=globex&route=%2Flogin");
}

TEST(RlsServiceTest, RejectsMalformedRequestsWithoutCallingStore) {
  FakeRateLimitStore store;
  const auto rules = make_test_registry();
  InProcessRlsHarness harness{store, rules};

  // Empty domain.
  {
    RateLimitRequest req;
    add_descriptor(req, "acme", "/v1/search");
    RateLimitResponse resp;
    grpc::ClientContext ctx;
    const auto status = harness.stub().ShouldRateLimit(&ctx, req, &resp);
    EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }

  // Empty descriptors.
  {
    RateLimitRequest req;
    req.set_domain("api");
    RateLimitResponse resp;
    grpc::ClientContext ctx;
    const auto status = harness.stub().ShouldRateLimit(&ctx, req, &resp);
    EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }

  // Explicit descriptor hits_addend == 0 invalidates the whole request upfront.
  {
    RateLimitRequest req;
    req.set_domain("api");
    add_descriptor(req, "acme", "/v1/search");
    add_descriptor(req, "acme", "/login");
    req.mutable_descriptors(1)->mutable_hits_addend()->set_value(0);
    RateLimitResponse resp;
    grpc::ClientContext ctx;
    const auto status = harness.stub().ShouldRateLimit(&ctx, req, &resp);
    EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }

  EXPECT_TRUE(store.calls().empty());
}

TEST(RlsServiceTest, UnknownDescriptorReturnsOkWithoutCallingStore) {
  FakeRateLimitStore store;
  const auto rules = make_test_registry();
  InProcessRlsHarness harness{store, rules};

  RateLimitRequest req;
  req.set_domain("api");
  add_descriptor(req, "acme", "/v1/unconfigured");

  RateLimitResponse resp;
  grpc::ClientContext ctx;
  const auto status = harness.stub().ShouldRateLimit(&ctx, req, &resp);
  ASSERT_TRUE(status.ok());
  EXPECT_EQ(resp.overall_code(), RateLimitResponse::OK);
  ASSERT_EQ(resp.statuses_size(), 1);
  EXPECT_EQ(resp.statuses(0).code(), RateLimitResponse::OK);
  EXPECT_TRUE(store.calls().empty());
}

TEST(RlsServiceTest, MapsStoreErrorsToDeterministicGrpcStatuses) {
  FakeRateLimitStore store;
  const auto rules = make_test_registry();
  InProcessRlsHarness harness{store, rules};

  const struct {
    StoreErrorKind kind;
    grpc::StatusCode expected;
  } cases[] = {
      {StoreErrorKind::timeout, grpc::StatusCode::DEADLINE_EXCEEDED},
      {StoreErrorKind::pool_exhausted, grpc::StatusCode::RESOURCE_EXHAUSTED},
      {StoreErrorKind::connect, grpc::StatusCode::UNAVAILABLE},
      {StoreErrorKind::other, grpc::StatusCode::UNAVAILABLE},
      {StoreErrorKind::script, grpc::StatusCode::INTERNAL},
  };

  for (const auto &tc : cases) {
    store.set_handler([&](std::string_view, const LimitConfig &) {
      return std::unexpected(StoreError{tc.kind, "injected failure"});
    });
    RateLimitRequest req;
    req.set_domain("api");
    add_descriptor(req, "acme", "/v1/search");
    RateLimitResponse resp;
    grpc::ClientContext ctx;
    const auto status = harness.stub().ShouldRateLimit(&ctx, req, &resp);
    EXPECT_EQ(status.error_code(), tc.expected)
        << "for StoreErrorKind=" << to_string(tc.kind);
  }
}

TEST(RlsServiceTest, TightDeadlineShedsBeforeCallingStore) {
  FakeRateLimitStore store;
  const auto rules = make_test_registry();
  RlsServiceConfig cfg;
  cfg.min_redis_budget = 200ms;
  InProcessRlsHarness harness{store, rules, cfg};

  RateLimitRequest req;
  req.set_domain("api");
  add_descriptor(req, "acme", "/v1/search");

  RateLimitResponse resp;
  grpc::ClientContext ctx;
  // Remaining budget (50ms) < min_redis_budget (200ms).
  ctx.set_deadline(std::chrono::system_clock::now() + 50ms);
  const auto status = harness.stub().ShouldRateLimit(&ctx, req, &resp);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  EXPECT_TRUE(store.calls().empty());
}

TEST(RlsServiceTest, ShedsExcessLoadWhenInflightLimitExceeded) {
  FakeRateLimitStore store;
  const auto rules = make_test_registry();
  RlsServiceConfig cfg;
  cfg.max_inflight_requests = 2;
  InProcessRlsHarness harness{store, rules, cfg};

  std::mutex gate_mu;
  std::condition_variable gate_cv;
  int inside = 0;
  bool release = false;

  store.set_handler(
      [&](std::string_view, const LimitConfig &) -> std::expected<Decision, StoreError> {
        std::unique_lock<std::mutex> lk{gate_mu};
        ++inside;
        gate_cv.notify_all();
        gate_cv.wait(lk, [&] { return release; });
        return Decision{.allowed = true, .remaining = 4, .retry_after_ms = 0};
      });

  auto fire_ok = [&] {
    RateLimitRequest req;
    req.set_domain("api");
    add_descriptor(req, "acme", "/v1/search");
    RateLimitResponse resp;
    grpc::ClientContext ctx;
    return harness.stub().ShouldRateLimit(&ctx, req, &resp);
  };

  grpc::Status s1;
  grpc::Status s2;
  std::thread t1{[&] { s1 = fire_ok(); }};
  std::thread t2{[&] { s2 = fire_ok(); }};

  {
    std::unique_lock<std::mutex> lk{gate_mu};
    const bool both_entered =
        gate_cv.wait_for(lk, 5s, [&] { return inside == 2; });
    if (!both_entered) {
      release = true;
      gate_cv.notify_all();
      lk.unlock();
      t1.join();
      t2.join();
      FAIL() << "timed out waiting for two callers to enter fake store; s1="
             << s1.error_message() << " s2=" << s2.error_message();
    }
  }

  // While 2 callers occupy the in-flight slots, a 3rd caller is shed fast.
  const grpc::Status s3 = fire_ok();
  EXPECT_EQ(s3.error_code(), grpc::StatusCode::RESOURCE_EXHAUSTED);

  {
    std::lock_guard<std::mutex> lk{gate_mu};
    release = true;
  }
  gate_cv.notify_all();
  t1.join();
  t2.join();

  EXPECT_TRUE(s1.ok()) << s1.error_message();
  EXPECT_TRUE(s2.ok()) << s2.error_message();
  EXPECT_EQ(harness.service().inflight(), 0);

  // Confirm slot recovery after drainage.
  EXPECT_TRUE(fire_ok().ok());
}
