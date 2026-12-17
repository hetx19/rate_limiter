#include "redis_store.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <exception>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace rl {

namespace {

std::string format_double(double value) {
  std::array<char, 32> buf{};
  auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value);
  if (ec == std::errc{}) {
    return std::string(buf.data(), ptr);
  }
  return std::to_string(value);
}

std::optional<StoreError> validate_acquire_input(std::string_view key,
                                                 const LimitConfig &cfg) {
  if (key.empty()) {
    return StoreError{StoreErrorKind::other,
                      "rate-limit key must not be empty"};
  }
  if (!std::isfinite(cfg.capacity) || cfg.capacity <= 0.0 ||
      !std::isfinite(cfg.rate_or_window) || cfg.rate_or_window <= 0.0 ||
      !std::isfinite(cfg.cost) || cfg.cost <= 0.0 || cfg.ttl_ms <= 0) {
    return StoreError{StoreErrorKind::other,
                      "invalid limit config: capacity, rate/window, cost, and "
                      "ttl_ms must be finite and > 0"};
  }
  return std::nullopt;
}

} // namespace

void RedisStore::validate_config(const RedisStoreConfig &cfg) {
  if (cfg.host.empty()) {
    throw std::invalid_argument{"RedisStore: host must not be empty"};
  }
  if (cfg.port <= 0 || cfg.port > 65535) {
    throw std::invalid_argument{"RedisStore: port must be in [1, 65535]"};
  }
  // hiredis treats 0ms connect/socket timeout and redis++ treats 0ms pool wait
  // timeout as blocking indefinitely, which violates our bounded-failure rule.
  if (cfg.connect_timeout <= std::chrono::milliseconds::zero()) {
    throw std::invalid_argument{"RedisStore: connect_timeout must be > 0ms"};
  }
  if (cfg.socket_timeout <= std::chrono::milliseconds::zero()) {
    throw std::invalid_argument{"RedisStore: socket_timeout must be > 0ms"};
  }
  if (cfg.pool_wait_timeout <= std::chrono::milliseconds::zero()) {
    throw std::invalid_argument{"RedisStore: pool_wait_timeout must be > 0ms"};
  }
  if (cfg.pool_size <= 0) {
    throw std::invalid_argument{"RedisStore: pool_size must be > 0"};
  }
  if (cfg.lua_dir.empty()) {
    throw std::invalid_argument{"RedisStore: lua_dir must not be empty"};
  }
}

RedisStore::RedisStore(RedisStoreConfig cfg) : cfg_{std::move(cfg)} {
  validate_config(cfg_);

  sw::redis::ConnectionOptions conn_opts;
  conn_opts.host = cfg_.host;
  conn_opts.port = cfg_.port;
  conn_opts.connect_timeout = cfg_.connect_timeout;
  conn_opts.socket_timeout = cfg_.socket_timeout;

  sw::redis::ConnectionPoolOptions pool_opts;
  pool_opts.size = static_cast<std::size_t>(cfg_.pool_size);
  pool_opts.wait_timeout = cfg_.pool_wait_timeout;

  // sw::redis::Redis has no default constructor; emplace into the optional so
  // the member is constructed once with validated options.
  redis_.emplace(conn_opts, pool_opts);

  // Eager load: fail fast at startup rather than on the first real request.
  try {
    tb_sha_ = load_script_file(cfg_.lua_dir / "token_bucket.lua", tb_source_);
    swc_sha_ = load_script_file(cfg_.lua_dir / "sliding_window_counter.lua",
                                swc_source_);
  } catch (const sw::redis::Error &e) {
    throw std::runtime_error(
        std::string{"RedisStore: failed to load scripts at startup: "} +
        e.what());
  }
}

std::string RedisStore::load_script_file(const std::filesystem::path &path,
                                         std::string &source_out) {
  std::ifstream f{path};
  if (!f) {
    throw std::runtime_error{"RedisStore: cannot open Lua script: " +
                             path.string()};
  }
  std::ostringstream buf;
  buf << f.rdbuf();
  source_out = buf.str();
  if (source_out.empty()) {
    throw std::runtime_error{"RedisStore: Lua script is empty: " +
                             path.string()};
  }
  // script_load returns the SHA1 that EVALSHA will reference.
  return redis_->script_load(source_out);
}

std::vector<std::string> RedisStore::build_argv(const LimitConfig &cfg) const {
  // Both Lua scripts expect {capacity_or_limit, rate_or_window, cost, ttl_ms}.
  // Use to_chars so small positive doubles (e.g. 1e-7) don't truncate to "0.000000".
  return {
      format_double(cfg.capacity),
      format_double(cfg.rate_or_window),
      format_double(cfg.cost),
      std::to_string(cfg.ttl_ms),
  };
}

std::vector<long long>
RedisStore::eval_script(const std::string &sha, const std::string &source,
                        const std::string &key,
                        const std::vector<std::string> &argv) {
  std::vector<std::string> keys{key};
  try {
    // Use the 5-argument iterator overload because the 3-argument overload
    // only accepts initializer_list<StringView>, not vector<string>.
    return redis_->evalsha<std::vector<long long>>(
        sha, keys.begin(), keys.end(), argv.begin(), argv.end());
  } catch (const sw::redis::ReplyError &e) {
    // NOSCRIPT guarantees the script cache missed and nothing ran, so reloading
    // and retrying once is safe; timeouts and I/O errors are not ReplyError.
    if (std::string_view{e.what()}.starts_with("NOSCRIPT")) {
      const auto reloaded_sha = redis_->script_load(source);
      return redis_->evalsha<std::vector<long long>>(
          reloaded_sha, keys.begin(), keys.end(), argv.begin(), argv.end());
    }
    throw;
  }
}

std::expected<Decision, StoreError>
RedisStore::acquire(std::string_view key, const LimitConfig &cfg) {
  if (auto err = validate_acquire_input(key, cfg)) {
    return std::unexpected(*err);
  }

  try {
    const auto &sha =
        (cfg.algorithm == Algorithm::token_bucket) ? tb_sha_ : swc_sha_;
    const auto &source =
        (cfg.algorithm == Algorithm::token_bucket) ? tb_source_ : swc_source_;
    const auto argv = build_argv(cfg);
    const auto reply = eval_script(sha, source, std::string{key}, argv);

    if (reply.size() != 3) {
      return std::unexpected(
          StoreError{StoreErrorKind::script,
                     "unexpected Lua reply length: expected 3 elements, got " +
                         std::to_string(reply.size())});
    }

    // Lua scripts return {allowed, remaining, retry_after_ms}.
    return Decision{
        .allowed = reply[0] != 0,
        .remaining = reply[1],
        .retry_after_ms = reply[2],
    };
  } catch (const sw::redis::Error &e) {
    return std::unexpected(classify_exception(e));
  } catch (const std::exception &e) {
    // Guarantee no implementation/std exception escapes the store boundary.
    return std::unexpected(StoreError{StoreErrorKind::other, e.what()});
  }
}

StoreError RedisStore::classify_exception(const sw::redis::Error &e) noexcept {
  std::string_view msg{e.what()};

  // Pool exhaustion must be checked first: redis-plus-plus raises base
  // sw::redis::Error("Failed to fetch a connection in N milliseconds"), which
  // contains "connection" and could otherwise confuse substring rules.
  if (msg.find("Failed to fetch a connection") != std::string_view::npos) {
    return {StoreErrorKind::pool_exhausted, "connection pool wait timed out"};
  }

  // redis++ maps ETIMEDOUT/EAGAIN/EWOULDBLOCK to TimeoutError; the substring
  // fallback catches base Error instances used in classification tests.
  if (dynamic_cast<const sw::redis::TimeoutError *>(&e) != nullptr ||
      msg.find("timed out") != std::string_view::npos ||
      msg.find("timeout") != std::string_view::npos ||
      msg.find("Resource temporarily unavailable") != std::string_view::npos) {
    return {StoreErrorKind::timeout, "command or connect deadline exceeded"};
  }

  // Connection::Connector::connect() prefixes connect-stage failures with
  // "failed to connect to Redis (...)". Distinguish connect establishment
  // errors from mid-command I/O or EOF failures after EVALSHA was sent.
  if (msg.find("failed to connect") != std::string_view::npos ||
      msg.find("Connection refused") != std::string_view::npos ||
      msg.find("No route to host") != std::string_view::npos ||
      msg.find("Network is unreachable") != std::string_view::npos ||
      msg.find("Name or service not known") != std::string_view::npos ||
      msg.find("nodename nor servname") != std::string_view::npos) {
    return {StoreErrorKind::connect, "failed to connect to Redis"};
  }

  // Server reply errors (ERR, WRONGTYPE, READONLY, etc.) arrive as ReplyError.
  if (dynamic_cast<const sw::redis::ReplyError *>(&e) != nullptr ||
      msg.find("ERR") != std::string_view::npos ||
      msg.find("WRONGTYPE") != std::string_view::npos ||
      msg.find("NOSCRIPT") != std::string_view::npos) {
    return {StoreErrorKind::script, std::string{msg}};
  }

  // ClosedError / non-timeout IoError mid-command, ProtoError, OomError, etc.
  return {StoreErrorKind::other, std::string{msg}};
}

} // namespace rl
