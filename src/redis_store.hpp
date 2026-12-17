#pragma once

// Private implementation header for RedisStore.
// Not installed in include/rl/ — redis-plus-plus types must not appear in the
// public interface. Only redis_store.cpp and integration tests include this.

#include <rl/store.hpp>
#include <sw/redis++/redis++.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace rl {

struct RedisStoreConfig {
  std::string host = "127.0.0.1";
  int port = 6379;

  // TCP connection establishment deadline (must be > 0; 0 means infinite in
  // hiredis).
  std::chrono::milliseconds connect_timeout = std::chrono::milliseconds{200};

  // Per-command read/write round-trip deadline (must be > 0; 0 means
  // infinite). Client-side only: a timeout here does NOT prove the script did
  // not execute. See architecture.md §8 for the ambiguity discussion.
  std::chrono::milliseconds socket_timeout = std::chrono::milliseconds{50};

  // Max time a caller waits for an idle connection from the pool (must be >
  // 0). Exhausting this budget yields StoreErrorKind::pool_exhausted, not a
  // hang.
  std::chrono::milliseconds pool_wait_timeout = std::chrono::milliseconds{30};

  int pool_size = 8;

  // Directory containing token_bucket.lua and sliding_window_counter.lua.
  std::filesystem::path lua_dir;
};

class RedisStore final : public IRateLimitStore {
public:
  // Opens the connection pool and preloads both Lua scripts via SCRIPT LOAD.
  // Throws std::invalid_argument on bad config, std::runtime_error if script loading fails.
  explicit RedisStore(RedisStoreConfig cfg);

  ~RedisStore() override = default;

  RedisStore(const RedisStore &) = delete;
  RedisStore &operator=(const RedisStore &) = delete;
  RedisStore(RedisStore &&) = default;
  RedisStore &operator=(RedisStore &&) = delete;

  [[nodiscard]] std::expected<Decision, StoreError>
  acquire(std::string_view key, const LimitConfig &cfg) override;

  // Translates a redis++ exception into a StoreError.
  // Public so integration tests can verify classification against real and
  // crafted exceptions.
  static StoreError classify_exception(const sw::redis::Error &e) noexcept;

private:
  static void validate_config(const RedisStoreConfig &cfg);

  // Reads the Lua source from path into source_out, loads it into Redis via
  // SCRIPT LOAD, and returns the resulting SHA1.
  std::string load_script_file(const std::filesystem::path &path,
                               std::string &source_out);

  // Builds the ARGV vector in the positional order both Lua scripts expect:
  // {capacity_or_limit, rate_or_window, cost, ttl_ms}.
  std::vector<std::string> build_argv(const LimitConfig &cfg) const;

  // Executes EVALSHA, handling NOSCRIPT by reloading the script and retrying
  // exactly once. NOSCRIPT is the only error category that permits a retry:
  // the server has asserted the script did not run, so the retry is safe.
  std::vector<long long> eval_script(const std::string &sha,
                                     const std::string &source,
                                     const std::string &key,
                                     const std::vector<std::string> &argv);

  RedisStoreConfig cfg_;
  std::optional<sw::redis::Redis>
      redis_;             // optional because Redis has no default ctor
  std::string tb_sha_;    // SHA1 of token_bucket.lua after SCRIPT LOAD
  std::string swc_sha_;   // SHA1 of sliding_window_counter.lua
  std::string tb_source_; // raw source retained for NOSCRIPT reload
  std::string swc_source_;
};

} // namespace rl
