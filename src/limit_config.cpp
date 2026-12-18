#include "limit_config.hpp"

#include <yyjson.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rl {

namespace {

std::string escape_key_component(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char ch : s) {
    // Percent-encode Cluster hash-tag braces and key delimiters so untrusted
    // descriptor values cannot inject extra slots or collide across keys.
    if (ch == '{' || ch == '}' || ch == ':' || ch == '=' || ch == '&' ||
        ch == '%' || ch == '/') {
      char buf[4];
      std::snprintf(buf, sizeof(buf), "%%%02X", ch);
      out.append(buf);
    } else {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

std::string require_nonempty_string(yyjson_val *obj, const char *field,
                                    std::size_t rule_idx) {
  yyjson_val *v = yyjson_obj_get(obj, field);
  if (!v || !yyjson_is_str(v)) {
    throw std::invalid_argument{"rule[" + std::to_string(rule_idx) +
                                "]: missing or non-string field '" + field +
                                "'"};
  }
  std::string s{yyjson_get_str(v), yyjson_get_len(v)};
  if (s.empty()) {
    throw std::invalid_argument{"rule[" + std::to_string(rule_idx) +
                                "]: field '" + field + "' must not be empty"};
  }
  return s;
}

double require_positive_double(yyjson_val *obj, const char *field,
                               std::size_t rule_idx) {
  yyjson_val *v = yyjson_obj_get(obj, field);
  if (!v || !yyjson_is_num(v)) {
    throw std::invalid_argument{"rule[" + std::to_string(rule_idx) +
                                "]: missing or non-numeric field '" + field +
                                "'"};
  }
  const double d = yyjson_get_num(v);
  if (!std::isfinite(d) || d <= 0.0) {
    throw std::invalid_argument{"rule[" + std::to_string(rule_idx) +
                                "]: field '" + field +
                                "' must be finite and > 0"};
  }
  return d;
}

int64_t require_positive_int64(yyjson_val *obj, const char *field,
                               std::size_t rule_idx) {
  yyjson_val *v = yyjson_obj_get(obj, field);
  if (!v || (!yyjson_is_int(v) && !yyjson_is_uint(v))) {
    throw std::invalid_argument{"rule[" + std::to_string(rule_idx) +
                                "]: missing or non-integer field '" + field +
                                "'"};
  }
  if (yyjson_is_uint(v)) {
    const uint64_t u = yyjson_get_uint(v);
    if (u == 0 ||
        u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      throw std::invalid_argument{"rule[" + std::to_string(rule_idx) +
                                  "]: field '" + field +
                                  "' out of positive int64 range"};
    }
    return static_cast<int64_t>(u);
  }
  const int64_t val = yyjson_get_sint(v);
  if (val <= 0) {
    throw std::invalid_argument{"rule[" + std::to_string(rule_idx) +
                                "]: field '" + field + "' must be > 0"};
  }
  return val;
}

Algorithm parse_algorithm(std::string_view s, std::size_t rule_idx) {
  if (s == "token_bucket") {
    return Algorithm::token_bucket;
  }
  if (s == "sliding_window_counter") {
    return Algorithm::sliding_window_counter;
  }
  throw std::invalid_argument{"rule[" + std::to_string(rule_idx) +
                              "]: unknown algorithm '" + std::string{s} + "'"};
}

FailurePolicy parse_failure_policy(std::string_view s, std::size_t rule_idx) {
  if (s == "FAIL_OPEN") {
    return FailurePolicy::fail_open;
  }
  if (s == "FAIL_CLOSED") {
    return FailurePolicy::fail_closed;
  }
  if (s == "LOCAL_BOUNDED") {
    return FailurePolicy::local_bounded;
  }
  throw std::invalid_argument{"rule[" + std::to_string(rule_idx) +
                              "]: unknown failure_policy '" + std::string{s} +
                              "'"};
}

std::string canonical_rule_signature(std::string_view domain,
                                     const std::vector<DescriptorEntry> &desc) {
  std::string sig = escape_key_component(domain);
  sig.push_back('/');
  for (std::size_t i = 0; i < desc.size(); ++i) {
    if (i > 0) {
      sig.push_back('&');
    }
    sig.append(escape_key_component(desc[i].key));
    sig.push_back('=');
    sig.append(escape_key_component(desc[i].value));
  }
  return sig;
}

bool descriptors_match(const std::vector<DescriptorEntry> &pattern,
                       const std::vector<DescriptorEntry> &request,
                       bool allow_wildcard) {
  if (pattern.size() != request.size()) {
    return false;
  }
  for (std::size_t i = 0; i < pattern.size(); ++i) {
    if (pattern[i].key != request[i].key) {
      return false;
    }
    if (pattern[i].value == request[i].value) {
      continue;
    }
    if (allow_wildcard && pattern[i].value == "*" &&
        !request[i].value.empty()) {
      continue;
    }
    return false;
  }
  return true;
}

} // namespace

RuleRegistry RuleRegistry::from_file(const std::filesystem::path &path) {
  std::ifstream f{path};
  if (!f) {
    throw std::runtime_error{"RuleRegistry: cannot open config file: " +
                             path.string()};
  }
  std::ostringstream buf;
  buf << f.rdbuf();
  return from_string(buf.str());
}

RuleRegistry RuleRegistry::from_string(std::string_view json) {
  yyjson_read_err err{};
  std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc{
      yyjson_read_opts(const_cast<char *>(json.data()), json.size(), 0, nullptr,
                       &err),
      &yyjson_doc_free};
  if (!doc) {
    throw std::invalid_argument{
        std::string{"RuleRegistry: invalid JSON: "} +
        (err.msg ? err.msg : "parse error")};
  }

  yyjson_val *root = yyjson_doc_get_root(doc.get());
  if (!root || !yyjson_is_obj(root)) {
    throw std::invalid_argument{
        "RuleRegistry: root JSON value must be an object"};
  }

  yyjson_val *rules_arr = yyjson_obj_get(root, "rules");
  if (!rules_arr || !yyjson_is_arr(rules_arr)) {
    throw std::invalid_argument{
        "RuleRegistry: missing or non-array 'rules' field"};
  }

  std::vector<LimitRule> parsed;
  parsed.reserve(yyjson_arr_size(rules_arr));
  std::unordered_set<std::string> seen_signatures;

  std::size_t idx = 0;
  std::size_t max = 0;
  yyjson_val *item = nullptr;
  yyjson_arr_foreach(rules_arr, idx, max, item) {
    if (!yyjson_is_obj(item)) {
      throw std::invalid_argument{"rule[" + std::to_string(idx) +
                                  "]: entry must be an object"};
    }

    LimitRule rule;
    rule.domain = require_nonempty_string(item, "domain", idx);

    yyjson_val *desc_arr = yyjson_obj_get(item, "descriptors");
    if (!desc_arr || !yyjson_is_arr(desc_arr) ||
        yyjson_arr_size(desc_arr) == 0) {
      throw std::invalid_argument{
          "rule[" + std::to_string(idx) +
          "]: 'descriptors' must be a non-empty array"};
    }

    std::unordered_set<std::string> seen_keys;
    std::size_t d_idx = 0;
    std::size_t d_max = 0;
    yyjson_val *d_item = nullptr;
    yyjson_arr_foreach(desc_arr, d_idx, d_max, d_item) {
      if (!yyjson_is_obj(d_item)) {
        throw std::invalid_argument{"rule[" + std::to_string(idx) +
                                    "]: descriptor[" + std::to_string(d_idx) +
                                    "] must be an object"};
      }
      DescriptorEntry entry{
          .key = require_nonempty_string(d_item, "key", idx),
          .value = require_nonempty_string(d_item, "value", idx),
      };
      if (!seen_keys.insert(entry.key).second) {
        throw std::invalid_argument{"rule[" + std::to_string(idx) +
                                    "]: duplicate descriptor key '" +
                                    entry.key + "'"};
      }
      rule.descriptors.push_back(std::move(entry));
    }

    const std::string sig =
        canonical_rule_signature(rule.domain, rule.descriptors);
    if (!seen_signatures.insert(sig).second) {
      throw std::invalid_argument{"rule[" + std::to_string(idx) +
                                  "]: duplicate rule for " + sig};
    }

    yyjson_val *tag_val = yyjson_obj_get(item, "hash_tag_key");
    if (tag_val != nullptr) {
      if (!yyjson_is_str(tag_val) || yyjson_get_len(tag_val) == 0) {
        throw std::invalid_argument{
            "rule[" + std::to_string(idx) +
            "]: 'hash_tag_key' must be a non-empty string when provided"};
      }
      rule.hash_tag_key.assign(yyjson_get_str(tag_val),
                               yyjson_get_len(tag_val));
      if (!seen_keys.contains(rule.hash_tag_key)) {
        throw std::invalid_argument{
            "rule[" + std::to_string(idx) +
            "]: 'hash_tag_key' must match one of the rule's descriptor keys"};
      }
    } else {
      rule.hash_tag_key = rule.descriptors.front().key;
    }

    yyjson_val *name_val = yyjson_obj_get(item, "name");
    if (name_val != nullptr) {
      if (!yyjson_is_str(name_val) || yyjson_get_len(name_val) == 0) {
        throw std::invalid_argument{
            "rule[" + std::to_string(idx) +
            "]: 'name' must be a non-empty string when provided"};
      }
      rule.name.assign(yyjson_get_str(name_val), yyjson_get_len(name_val));
    } else {
      rule.name = sig;
    }

    const std::string alg_str = require_nonempty_string(item, "algorithm", idx);
    const std::string pol_str =
        require_nonempty_string(item, "failure_policy", idx);

    rule.base_config = LimitConfig{
        .algorithm = parse_algorithm(alg_str, idx),
        .capacity = require_positive_double(item, "capacity", idx),
        .rate_or_window = require_positive_double(item, "rate_or_window", idx),
        .cost = 1.0,
        .ttl_ms = require_positive_int64(item, "ttl_ms", idx),
    };
    rule.failure_policy = parse_failure_policy(pol_str, idx);

    parsed.push_back(std::move(rule));
  }

  return RuleRegistry{std::move(parsed)};
}

std::optional<MatchedRule>
RuleRegistry::lookup(std::string_view domain,
                     const std::vector<DescriptorEntry> &entries) const {
  if (domain.empty() || entries.empty()) {
    return std::nullopt;
  }

  // Exact matches always win over wildcard ("*") matches.
  for (const auto &rule : rules_) {
    if (rule.domain == domain &&
        descriptors_match(rule.descriptors, entries, false)) {
      return MatchedRule{&rule, build_redis_key(rule, entries)};
    }
  }
  for (const auto &rule : rules_) {
    if (rule.domain == domain &&
        descriptors_match(rule.descriptors, entries, true)) {
      return MatchedRule{&rule, build_redis_key(rule, entries)};
    }
  }
  return std::nullopt;
}

std::string
RuleRegistry::build_redis_key(const LimitRule &rule,
                              const std::vector<DescriptorEntry> &entries) {
  std::string_view tag_value = entries.front().value;
  for (const auto &e : entries) {
    if (e.key == rule.hash_tag_key) {
      tag_value = e.value;
      break;
    }
  }

  const std::string_view alg_tag =
      (rule.base_config.algorithm == Algorithm::token_bucket) ? "tb" : "swc";

  std::string key;
  key.reserve(64);
  key.append("rl:{");
  key.append(escape_key_component(tag_value));
  key.append("}:");
  key.append(alg_tag);
  key.push_back(':');
  key.append(canonical_rule_signature(rule.domain, entries));
  return key;
}

} // namespace rl
