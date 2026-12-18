#pragma once

// Static startup rate-limit rule registry mapping Envoy (domain, descriptors)
// to algorithm parameters, explicit failure policy, and hash-tagged Redis keys.

#include <rl/store.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rl {

enum class FailurePolicy { fail_open, fail_closed, local_bounded };

[[nodiscard]] constexpr std::string_view
to_string(FailurePolicy policy) noexcept {
  switch (policy) {
  case FailurePolicy::fail_open:
    return "FAIL_OPEN";
  case FailurePolicy::fail_closed:
    return "FAIL_CLOSED";
  case FailurePolicy::local_bounded:
    return "LOCAL_BOUNDED";
  }
  return "LOCAL_BOUNDED";
}

struct DescriptorEntry {
  std::string key;
  std::string value;

  bool operator==(const DescriptorEntry &) const = default;
};

struct LimitRule {
  std::string name;
  std::string domain;
  std::vector<DescriptorEntry> descriptors;
  std::string hash_tag_key; // key whose request value supplies Redis {tag}
  LimitConfig base_config;  // cost is populated per request from hits_addend
  FailurePolicy failure_policy;
};

struct MatchedRule {
  const LimitRule *rule;
  std::string redis_key;
};

// Immutable after construction so concurrent gRPC threads read safely without locks.
class RuleRegistry {
public:
  RuleRegistry() = default;

  // Loads and validates rules from a JSON file; throws std::runtime_error on I/O
  // failure and std::invalid_argument on schema/validation violations.
  [[nodiscard]] static RuleRegistry
  from_file(const std::filesystem::path &path);

  // Parses and validates rules from a JSON string.
  [[nodiscard]] static RuleRegistry from_string(std::string_view json);

  // Finds the first exact match, falling back to a wildcard ("*") value match.
  // Returns std::nullopt when no rule matches (caller treats as unthrottled).
  [[nodiscard]] std::optional<MatchedRule>
  lookup(std::string_view domain,
         const std::vector<DescriptorEntry> &entries) const;

  [[nodiscard]] std::size_t size() const noexcept { return rules_.size(); }

  // Formats rl:{<tag>}:<tb|swc>:<domain>/<k1>=<v1>&<k2>=<v2> with reserved
  // delimiters escaped so request values cannot alter the Cluster hash tag.
  [[nodiscard]] static std::string
  build_redis_key(const LimitRule &rule,
                  const std::vector<DescriptorEntry> &entries);

private:
  explicit RuleRegistry(std::vector<LimitRule> rules)
      : rules_{std::move(rules)} {}

  std::vector<LimitRule> rules_;
};

} // namespace rl
