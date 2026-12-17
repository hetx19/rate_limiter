#include <rl/store.hpp>

#include "redis_store.hpp"

#include <chrono>
#include <stdexcept>

#include <gtest/gtest.h>

using namespace rl;
using namespace std::chrono_literals;

namespace {

RedisStoreConfig valid_offline_cfg() {
  RedisStoreConfig cfg;
  cfg.lua_dir = "/nonexistent/but/nonempty";
  return cfg;
}

}  // namespace

TEST(StoreContractTest, StoreErrorKindToStringLabelsAreStable) {
  EXPECT_EQ(to_string(StoreErrorKind::timeout), "timeout");
  EXPECT_EQ(to_string(StoreErrorKind::connect), "connect");
  EXPECT_EQ(to_string(StoreErrorKind::pool_exhausted), "pool_exhausted");
  EXPECT_EQ(to_string(StoreErrorKind::script), "script");
  EXPECT_EQ(to_string(StoreErrorKind::other), "other");
}

TEST(RedisStoreConfigTest, RejectsInvalidConfigWithoutConnecting) {
  {
    auto cfg = valid_offline_cfg();
    cfg.host.clear();
    EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
  }
  {
    auto cfg = valid_offline_cfg();
    cfg.port = 0;
    EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
  }
  {
    auto cfg = valid_offline_cfg();
    cfg.port = 65536;
    EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
  }
  {
    auto cfg = valid_offline_cfg();
    cfg.connect_timeout = 0ms;
    EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
  }
  {
    auto cfg = valid_offline_cfg();
    cfg.socket_timeout = 0ms;
    EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
  }
  {
    auto cfg = valid_offline_cfg();
    cfg.pool_wait_timeout = -1ms;
    EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
  }
  {
    auto cfg = valid_offline_cfg();
    cfg.pool_size = 0;
    EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
  }
  {
    auto cfg = valid_offline_cfg();
    cfg.lua_dir.clear();
    EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
  }
  {
    auto cfg = valid_offline_cfg();
    EXPECT_THROW({ RedisStore s{cfg}; }, std::runtime_error);
  }
}

TEST(RedisStoreClassifyTest, MapsAllErrorCategoriesOffline) {
  // Pool exhaustion must match before generic timeout/connect rules because
  // redis-plus-plus 1.3.13 throws base Error with "connection" in the message.
  {
    const sw::redis::Error e{"Failed to fetch a connection in 30 milliseconds"};
    EXPECT_EQ(RedisStore::classify_exception(e).kind,
              StoreErrorKind::pool_exhausted);
  }
  {
    const sw::redis::TimeoutError e{
        "Failed to get reply: Resource temporarily unavailable"};
    EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::timeout);
  }
  {
    const sw::redis::Error e{"Operation timed out"};
    EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::timeout);
  }
  {
    const sw::redis::IoError e{
        "failed to connect to Redis (127.0.0.1:16379): Connection refused"};
    EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::connect);
  }
  {
    const sw::redis::IoError e{"Name or service not known"};
    EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::connect);
  }
  {
    const sw::redis::ReplyError e{"WRONGTYPE Operation against a key"};
    EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::script);
  }
  {
    const sw::redis::ClosedError e{"Server closed the connection"};
    EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::other);
  }
}
