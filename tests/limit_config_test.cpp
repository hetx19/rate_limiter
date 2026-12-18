#include "limit_config.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace rl;

TEST(RuleRegistryTest, LoadsValidFileFromDisk) {
  const auto unique_id =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const auto path = std::filesystem::temp_directory_path() /
                    ("rl_rules_test_" + std::to_string(unique_id) + ".json");

  {
    std::ofstream out{path};
    ASSERT_TRUE(out.is_open());
    out << R"({
      "rules": [
        {
          "name": "disk_rule",
          "domain": "edge",
          "descriptors": [{"key": "tenant", "value": "t1"}],
          "algorithm": "token_bucket",
          "capacity": 20,
          "rate_or_window": 4,
          "ttl_ms": 30000,
          "failure_policy": "LOCAL_BOUNDED"
        }
      ]
    })";
  }

  struct Cleanup {
    std::filesystem::path p;
    ~Cleanup() { std::filesystem::remove(p); }
  } cleanup{path};

  const auto registry = RuleRegistry::from_file(path);
  EXPECT_EQ(registry.size(), 1u);
  const auto matched = registry.lookup("edge", {{"tenant", "t1"}});
  ASSERT_TRUE(matched.has_value());
  EXPECT_EQ(matched->rule->name, "disk_rule");
}

TEST(RuleRegistryTest, ParsesValidRulesAndBuildsHashTaggedKeys) {
  const std::string json = R"({
    "rules": [
      {
        "name": "acme_search",
        "domain": "api",
        "descriptors": [
          {"key": "tenant", "value": "acme"},
          {"key": "route", "value": "/v1/search"}
        ],
        "algorithm": "token_bucket",
        "capacity": 100,
        "rate_or_window": 25.5,
        "ttl_ms": 60000,
        "failure_policy": "LOCAL_BOUNDED"
      },
      {
        "domain": "auth",
        "descriptors": [
          {"key": "route", "value": "/login"},
          {"key": "ip", "value": "*"}
        ],
        "hash_tag_key": "ip",
        "algorithm": "sliding_window_counter",
        "capacity": 10,
        "rate_or_window": 5000,
        "ttl_ms": 15000,
        "failure_policy": "FAIL_CLOSED"
      }
    ]
  })";

  const auto registry = RuleRegistry::from_string(json);
  EXPECT_EQ(registry.size(), 2u);

  const auto exact = registry.lookup(
      "api", {{"tenant", "acme"}, {"route", "/v1/search"}});
  ASSERT_TRUE(exact.has_value());
  EXPECT_EQ(exact->rule->name, "acme_search");
  EXPECT_EQ(exact->rule->base_config.algorithm, Algorithm::token_bucket);
  EXPECT_DOUBLE_EQ(exact->rule->base_config.capacity, 100.0);
  EXPECT_DOUBLE_EQ(exact->rule->base_config.rate_or_window, 25.5);
  EXPECT_EQ(exact->rule->base_config.ttl_ms, 60000);
  EXPECT_EQ(exact->rule->failure_policy, FailurePolicy::local_bounded);
  EXPECT_EQ(exact->redis_key,
            "rl:{acme}:tb:api/tenant=acme&route=%2Fv1%2Fsearch");

  const auto wildcard = registry.lookup(
      "auth", {{"route", "/login"}, {"ip", "10.0.0.1"}});
  ASSERT_TRUE(wildcard.has_value());
  EXPECT_EQ(wildcard->rule->base_config.algorithm,
            Algorithm::sliding_window_counter);
  EXPECT_EQ(wildcard->rule->failure_policy, FailurePolicy::fail_closed);
  EXPECT_EQ(wildcard->redis_key, "rl:{10.0.0.1}:swc:auth/route=%2Flogin&ip=10.0.0.1");

  // Unmatched domain or descriptor returns nullopt.
  EXPECT_FALSE(registry.lookup("unknown", {{"tenant", "acme"}}).has_value());
  EXPECT_FALSE(
      registry.lookup("api", {{"tenant", "globex"}, {"route", "/v1/search"}})
          .has_value());
}

TEST(RuleRegistryTest, ExactMatchTakesPrecedenceOverWildcard) {
  const std::string json = R"({
    "rules": [
      {
        "name": "wildcard",
        "domain": "api",
        "descriptors": [{"key": "tenant", "value": "*"}],
        "algorithm": "token_bucket",
        "capacity": 10,
        "rate_or_window": 1,
        "ttl_ms": 10000,
        "failure_policy": "FAIL_OPEN"
      },
      {
        "name": "vip",
        "domain": "api",
        "descriptors": [{"key": "tenant", "value": "vip"}],
        "algorithm": "token_bucket",
        "capacity": 1000,
        "rate_or_window": 100,
        "ttl_ms": 10000,
        "failure_policy": "LOCAL_BOUNDED"
      }
    ]
  })";

  const auto registry = RuleRegistry::from_string(json);
  const auto vip = registry.lookup("api", {{"tenant", "vip"}});
  ASSERT_TRUE(vip.has_value());
  EXPECT_EQ(vip->rule->name, "vip");
  EXPECT_DOUBLE_EQ(vip->rule->base_config.capacity, 1000.0);
}

TEST(RuleRegistryTest, EscapesClusterBracesInDescriptorValues) {
  const std::string json = R"({
    "rules": [
      {
        "domain": "api",
        "descriptors": [{"key": "tenant", "value": "*"}],
        "algorithm": "token_bucket",
        "capacity": 5,
        "rate_or_window": 1,
        "ttl_ms": 5000,
        "failure_policy": "FAIL_CLOSED"
      }
    ]
  })";

  const auto registry = RuleRegistry::from_string(json);
  const auto matched = registry.lookup("api", {{"tenant", "bad}{tag"}});
  ASSERT_TRUE(matched.has_value());
  EXPECT_EQ(matched->redis_key, "rl:{bad%7D%7Btag}:tb:api/tenant=bad%7D%7Btag");
}

TEST(RuleRegistryTest, RejectsInvalidConfigurations) {
  // Missing explicit failure_policy is rejected (no silent FAIL_OPEN default).
  EXPECT_THROW(
      (void)RuleRegistry::from_string(R"({
        "rules": [{
          "domain": "api",
          "descriptors": [{"key": "k", "value": "v"}],
          "algorithm": "token_bucket",
          "capacity": 10,
          "rate_or_window": 5,
          "ttl_ms": 5000
        }]
      })"),
      std::invalid_argument);

  // Unknown algorithm.
  EXPECT_THROW(
      (void)RuleRegistry::from_string(R"({
        "rules": [{
          "domain": "api",
          "descriptors": [{"key": "k", "value": "v"}],
          "algorithm": "leaky_bucket",
          "capacity": 10,
          "rate_or_window": 5,
          "ttl_ms": 5000,
          "failure_policy": "LOCAL_BOUNDED"
        }]
      })"),
      std::invalid_argument);

  // Non-positive capacity.
  EXPECT_THROW(
      (void)RuleRegistry::from_string(R"({
        "rules": [{
          "domain": "api",
          "descriptors": [{"key": "k", "value": "v"}],
          "algorithm": "token_bucket",
          "capacity": 0,
          "rate_or_window": 5,
          "ttl_ms": 5000,
          "failure_policy": "LOCAL_BOUNDED"
        }]
      })"),
      std::invalid_argument);

  // Non-positive ttl_ms.
  EXPECT_THROW(
      (void)RuleRegistry::from_string(R"({
        "rules": [{
          "domain": "api",
          "descriptors": [{"key": "k", "value": "v"}],
          "algorithm": "token_bucket",
          "capacity": 10,
          "rate_or_window": 5,
          "ttl_ms": 0,
          "failure_policy": "LOCAL_BOUNDED"
        }]
      })"),
      std::invalid_argument);

  // Invalid hash_tag_key not present in descriptors.
  EXPECT_THROW(
      (void)RuleRegistry::from_string(R"({
        "rules": [{
          "domain": "api",
          "descriptors": [{"key": "k", "value": "v"}],
          "hash_tag_key": "missing",
          "algorithm": "token_bucket",
          "capacity": 10,
          "rate_or_window": 5,
          "ttl_ms": 5000,
          "failure_policy": "LOCAL_BOUNDED"
        }]
      })"),
      std::invalid_argument);

  // Duplicate rules.
  EXPECT_THROW(
      (void)RuleRegistry::from_string(R"({
        "rules": [
          {
            "domain": "api",
            "descriptors": [{"key": "k", "value": "v"}],
            "algorithm": "token_bucket",
            "capacity": 10,
            "rate_or_window": 5,
            "ttl_ms": 5000,
            "failure_policy": "LOCAL_BOUNDED"
          },
          {
            "domain": "api",
            "descriptors": [{"key": "k", "value": "v"}],
            "algorithm": "token_bucket",
            "capacity": 20,
            "rate_or_window": 5,
            "ttl_ms": 5000,
            "failure_policy": "LOCAL_BOUNDED"
          }
        ]
      })"),
      std::invalid_argument);

  // Non-existent file throws std::runtime_error.
  EXPECT_THROW((void)RuleRegistry::from_file("/nonexistent/rules.json"),
               std::runtime_error);
}
