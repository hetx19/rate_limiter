// Integration tests against a live Redis (docker compose -f deploy/docker-compose.yml up -d redis).
// Uses a separate HiredisAdmin connection for setup/teardown so the store's pool stays untouched.

#include "redis_store.hpp"

#include <gtest/gtest.h>
#include <hiredis/hiredis.h>

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace rl;
using namespace std::chrono_literals;

namespace {

class HiredisAdmin {
public:
    explicit HiredisAdmin(int port = 6379,
                          std::chrono::milliseconds cmd_timeout = 2000ms) {
        struct timeval connect_tv{0, 500'000};
        ctx_ = redisConnectWithTimeout("127.0.0.1", port, connect_tv);
        if (!ctx_ || ctx_->err) {
            std::string msg = ctx_ ? ctx_->errstr : "null context";
            if (ctx_) redisFree(ctx_);
            ctx_ = nullptr;
            throw std::runtime_error("HiredisAdmin: " + msg);
        }
        auto sec  = std::chrono::duration_cast<std::chrono::seconds>(cmd_timeout);
        auto usec = std::chrono::duration_cast<std::chrono::microseconds>(cmd_timeout - sec);
        struct timeval io_tv{sec.count(), static_cast<suseconds_t>(usec.count())};
        redisSetTimeout(ctx_, io_tv);
    }

    ~HiredisAdmin() {
        if (ctx_) redisFree(ctx_);
    }

    HiredisAdmin(const HiredisAdmin&)            = delete;
    HiredisAdmin& operator=(const HiredisAdmin&) = delete;

    void run(std::initializer_list<const char*> parts) {
        auto* r = exec(parts);
        if (r) freeReplyObject(r);
    }

    std::string run_string(std::initializer_list<const char*> parts) {
        auto* r = exec(parts);
        if (!r) {
            throw std::runtime_error("HiredisAdmin: null reply");
        }
        std::string out;
        if (r->str && r->len > 0) {
            out.assign(r->str, r->len);
        }
        freeReplyObject(r);
        return out;
    }

private:
    redisReply* exec(std::initializer_list<const char*> parts) {
        std::vector<const char*> argv;
        std::vector<std::size_t> lens;
        argv.reserve(parts.size());
        lens.reserve(parts.size());
        for (const char* p : parts) {
            argv.push_back(p);
            lens.push_back(std::strlen(p));
        }
        return static_cast<redisReply*>(
            redisCommandArgv(ctx_, static_cast<int>(argv.size()),
                             argv.data(), lens.data()));
    }

    redisContext* ctx_ = nullptr;
};

// Parses `cmdstat_<cmd>:calls=<N>,...` from `INFO commandstats`.
std::optional<long long> parse_cmdstat_calls(std::string_view info,
                                             std::string_view cmd) {
    const std::string needle = "cmdstat_" + std::string{cmd} + ":calls=";
    const auto pos = info.find(needle);
    if (pos == std::string_view::npos) {
        return 0;
    }
    const auto start = pos + needle.size();
    const auto end   = info.find(',', start);
    const auto num_sv = info.substr(start, end - start);
    long long calls = 0;
    const auto [ptr, ec] = std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), calls);
    if (ec != std::errc{}) {
        return std::nullopt;
    }
    return calls;
}

RedisStoreConfig default_cfg() {
    RedisStoreConfig c;
    c.lua_dir = RL_LUA_DIR;
    return c;
}

LimitConfig tb_cfg(double B = 10.0, double r = 5.0, double cost = 1.0) {
    return {Algorithm::token_bucket, B, r, cost, 60'000};
}

LimitConfig swc_cfg(double limit = 10.0, double window_ms = 5000.0, double cost = 1.0) {
    return {Algorithm::sliding_window_counter, limit, window_ms, cost, 60'000};
}

}  // namespace

class RedisStoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        HiredisAdmin{}.run({"FLUSHDB"});
    }

    void TearDown() override {
        // CLIENT UNPAUSE waits for any active pause to lift before returning,
        // ensuring Redis is unpaused before the next test starts.
        try {
            HiredisAdmin{}.run({"CLIENT", "UNPAUSE"});
        } catch (...) {}
    }
};

TEST_F(RedisStoreTest, BasicAllowReject) {
    RedisStore store{default_cfg()};
    const std::string key = "rl:{test}:basic";

    // Low refill rate (0.1/s) ensures negligible refill during the 10-call loop
    // so remaining tokens decrement deterministically from 9 down to 0.
    const auto cfg = tb_cfg(10.0, 0.1, 1.0);
    for (int i = 0; i < 10; ++i) {
        auto result = store.acquire(key + ":tb", cfg);
        ASSERT_TRUE(result.has_value()) << "request " << i << " failed: "
                                        << result.error().message;
        EXPECT_TRUE(result->allowed) << "request " << i << " should be admitted";
        EXPECT_EQ(result->retry_after_ms, 0);
        EXPECT_EQ(result->remaining, 9 - i);
    }

    {
        auto result = store.acquire(key + ":tb", cfg);
        ASSERT_TRUE(result.has_value());
        EXPECT_FALSE(result->allowed) << "11th request should be rejected";
        EXPECT_EQ(result->remaining, 0);
        EXPECT_GT(result->retry_after_ms, 0);
    }

    // Sliding window counter: limit=5 within 5000ms window.
    const std::string swc_key = key + ":swc";
    for (int i = 0; i < 5; ++i) {
        auto result = store.acquire(swc_key, swc_cfg(5.0, 5000.0));
        ASSERT_TRUE(result.has_value()) << "swc request " << i << " failed";
        EXPECT_TRUE(result->allowed);
        EXPECT_EQ(result->retry_after_ms, 0);
        EXPECT_EQ(result->remaining, 4 - i);
    }
    {
        auto result = store.acquire(swc_key, swc_cfg(5.0, 5000.0));
        ASSERT_TRUE(result.has_value());
        EXPECT_FALSE(result->allowed) << "6th SWC request should be rejected";
        EXPECT_EQ(result->remaining, 0);
        EXPECT_GT(result->retry_after_ms, 0);
    }
}

TEST_F(RedisStoreTest, ConcurrentAdmissionBound) {
    RedisStoreConfig cfg = default_cfg();
    cfg.pool_size = 8;
    RedisStore store{cfg};

    const std::string key     = "rl:{test}:concurrent";
    const int         threads = 8;
    const int         reqs    = 20;
    const double      B       = 20.0;
    const double      rate    = 5.0;

    std::atomic<int>  admitted{0};
    std::atomic<int>  rejected{0};
    std::atomic<bool> had_error{false};

    auto worker = [&] {
        for (int i = 0; i < reqs; ++i) {
            auto result = store.acquire(key, tb_cfg(B, rate));
            if (!result.has_value()) {
                had_error.store(true, std::memory_order_relaxed);
                return;
            }
            if (result->allowed) {
                admitted.fetch_add(1, std::memory_order_relaxed);
            } else {
                rejected.fetch_add(1, std::memory_order_relaxed);
            }
        }
    };

    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> pool;
    pool.reserve(threads);
    for (int i = 0; i < threads; ++i) {
        pool.emplace_back(worker);
    }
    for (auto& t : pool) {
        t.join();
    }
    const double elapsed_sec = std::chrono::duration<double>{
        std::chrono::steady_clock::now() - t0}.count();

    EXPECT_FALSE(had_error.load()) << "unexpected StoreError during concurrent test";

    // +1 accounts for floor truncation in Lua refill math.
    const int max_admitted = static_cast<int>(B + rate * elapsed_sec) + 1;
    EXPECT_LE(admitted.load(), max_admitted)
        << "admitted=" << admitted.load()
        << " max_admitted=" << max_admitted
        << " elapsed_sec=" << elapsed_sec;
    EXPECT_EQ(admitted.load() + rejected.load(), threads * reqs);
}

TEST_F(RedisStoreTest, CommandTimeout) {
    RedisStoreConfig cfg = default_cfg();
    cfg.socket_timeout    = 50ms;
    cfg.connect_timeout   = 200ms;
    cfg.pool_wait_timeout = 30ms;
    cfg.pool_size         = 1;
    RedisStore store{cfg};

    HiredisAdmin admin{};
    admin.run({"CONFIG", "RESETSTAT"});

    // CLIENT PAUSE returns +OK immediately, then blocks subsequent commands
    // from all clients for 300ms. Running synchronously avoids detached-thread
    // lifetime hazards under ASan/TSan.
    admin.run({"CLIENT", "PAUSE", "300", "ALL"});

    const auto t0      = std::chrono::steady_clock::now();
    const auto result  = store.acquire("rl:{test}:timeout", tb_cfg());
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    ASSERT_FALSE(result.has_value()) << "expected timeout error, got success";
    EXPECT_EQ(result.error().kind, StoreErrorKind::timeout)
        << "error was: " << result.error().message;

    // Consistent with configured 50ms socket_timeout (scheduling headroom below 200ms).
    EXPECT_GE(elapsed, 40ms);
    EXPECT_LT(elapsed, 200ms)
        << "timeout took "
        << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
        << "ms; expected < 200ms";

    // Wait for the 300ms pause to lift so we can inspect Redis commandstats.
    EXPECT_EQ(admin.run_string({"PING"}), "PONG");
    const auto stats = admin.run_string({"INFO", "commandstats"});
    const auto evalsha_calls = parse_cmdstat_calls(stats, "evalsha");
    ASSERT_TRUE(evalsha_calls.has_value());
    EXPECT_EQ(*evalsha_calls, 1) << "timed-out EVALSHA must not be retried automatically";

    // Timed-out socket must be marked broken and replaced cleanly on next call
    // rather than reading a late reply out of order.
    const auto after = store.acquire("rl:{test}:timeout:recovery", tb_cfg());
    ASSERT_TRUE(after.has_value()) << "pool failed to recover after timeout: "
                                   << after.error().message;
    EXPECT_TRUE(after->allowed);
}

TEST_F(RedisStoreTest, ConnectionRefused) {
    RedisStoreConfig cfg = default_cfg();
    cfg.port              = 16379; // nothing listening here
    cfg.connect_timeout   = 200ms;
    cfg.socket_timeout    = 100ms;
    cfg.pool_wait_timeout = 50ms;

    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_THROW({ RedisStore store{cfg}; }, std::runtime_error);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    EXPECT_LT(elapsed, 500ms);

    // Also verify real OS ECONNREFUSED via redis-plus-plus translates to
    // StoreErrorKind::connect through classify_exception().
    sw::redis::ConnectionOptions co;
    co.host            = "127.0.0.1";
    co.port            = 16379;
    co.connect_timeout = 200ms;
    co.socket_timeout  = 100ms;
    sw::redis::Redis raw_client{co};

    bool threw = false;
    const auto t1 = std::chrono::steady_clock::now();
    try {
        (void)raw_client.ping();
    } catch (const sw::redis::Error& e) {
        threw = true;
        const auto err = RedisStore::classify_exception(e);
        EXPECT_EQ(err.kind, StoreErrorKind::connect) << "raw msg: " << e.what();
    }
    const auto ping_elapsed = std::chrono::steady_clock::now() - t1;
    EXPECT_TRUE(threw);
    EXPECT_LT(ping_elapsed, 500ms);
}

TEST_F(RedisStoreTest, PoolExhaustion) {
    RedisStoreConfig cfg = default_cfg();
    cfg.pool_size         = 2;
    cfg.socket_timeout    = 1000ms; // exceeds pause so holders finish cleanly
    cfg.pool_wait_timeout = 100ms;
    RedisStore store{cfg};

    HiredisAdmin admin{};
    admin.run({"CLIENT", "PAUSE", "400", "ALL"});

    std::atomic<int> holders_started{0};
    std::atomic<int> holders_succeeded{0};
    auto holder = [&] {
        holders_started.fetch_add(1, std::memory_order_release);
        const auto r = store.acquire("rl:{test}:pool", tb_cfg());
        if (r.has_value()) {
            holders_succeeded.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::thread t1{holder};
    std::thread t2{holder};

    while (holders_started.load(std::memory_order_acquire) < 2) {
        std::this_thread::sleep_for(5ms);
    }
    // Give both holder threads time to enter ConnectionPool::fetch().
    std::this_thread::sleep_for(25ms);

    const auto t0      = std::chrono::steady_clock::now();
    const auto result  = store.acquire("rl:{test}:pool", tb_cfg());
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    t1.join();
    t2.join();

    ASSERT_FALSE(result.has_value()) << "expected pool_exhausted, got success";
    EXPECT_EQ(result.error().kind, StoreErrorKind::pool_exhausted)
        << "error was: " << result.error().message;
    EXPECT_GE(elapsed, 80ms);
    EXPECT_LT(elapsed, 350ms);

    // Holders had socket_timeout=1000ms > 400ms pause, so both must complete cleanly.
    EXPECT_EQ(holders_succeeded.load(), 2);

    const auto recovery = store.acquire("rl:{test}:pool:recovery", tb_cfg());
    EXPECT_TRUE(recovery.has_value()) << "pool did not recover after pause";
}

TEST_F(RedisStoreTest, NoscriptRecovery) {
    RedisStore store{default_cfg()};
    const std::string key = "rl:{test}:noscript";

    {
        const auto warm = store.acquire(key, tb_cfg());
        ASSERT_TRUE(warm.has_value()) << warm.error().message;
        EXPECT_TRUE(warm->allowed);
        EXPECT_EQ(warm->remaining, 9);
    }

    HiredisAdmin admin{};
    admin.run({"SCRIPT", "FLUSH", "SYNC"});
    admin.run({"CONFIG", "RESETSTAT"});

    const auto result = store.acquire(key, tb_cfg());
    ASSERT_TRUE(result.has_value())
        << "NOSCRIPT recovery failed: " << result.error().message;
    EXPECT_TRUE(result->allowed);
    EXPECT_EQ(result->retry_after_ms, 0);
    EXPECT_EQ(result->remaining, 8);

    // Confirm exact recovery behavior: 2 EVALSHA (1 NOSCRIPT + 1 retry) and 1 SCRIPT LOAD.
    const auto stats = admin.run_string({"INFO", "commandstats"});
    const auto evalsha_calls = parse_cmdstat_calls(stats, "evalsha");
    const auto script_calls  = parse_cmdstat_calls(stats, "script|load");
    ASSERT_TRUE(evalsha_calls.has_value());
    ASSERT_TRUE(script_calls.has_value());
    EXPECT_EQ(*evalsha_calls, 2);
    EXPECT_EQ(*script_calls, 1);
}

TEST_F(RedisStoreTest, ErrorClassification) {
    // 1. pool_exhausted: exact substring thrown by ConnectionPool::_wait_for_connection().
    {
        const sw::redis::Error e{"Failed to fetch a connection in 100 milliseconds"};
        EXPECT_EQ(RedisStore::classify_exception(e).kind,
                  StoreErrorKind::pool_exhausted);
    }

    // 2. timeout: real TimeoutError subclass + Linux/macOS string variants.
    {
        const sw::redis::TimeoutError e{"Failed to get reply: Resource temporarily unavailable"};
        EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::timeout);
    }
    {
        const sw::redis::Error e{"Operation timed out"};
        EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::timeout);
    }
    {
        const sw::redis::Error e{"Failed to get reply: Resource temporarily unavailable, err: 1, errno: 35"};
        EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::timeout);
    }

    // 3. connect: real IoError from Connector::connect() prefix + Connection refused.
    {
        const sw::redis::IoError e{"failed to connect to Redis (127.0.0.1:16379): Connection refused, err: 1, errno: 61"};
        EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::connect);
    }

    // 4. script: real Redis ReplyError via EVAL error() and via WRONGTYPE on an existing key.
    {
        sw::redis::ConnectionOptions co;
        co.host = "127.0.0.1";
        co.port = 6379;
        co.connect_timeout = 200ms;
        co.socket_timeout  = 200ms;
        sw::redis::Redis r{co};

        bool got_lua_err = false;
        try {
            (void)r.eval<long long>("return error('deliberate')", {"{test}:err"}, {});
        } catch (const sw::redis::Error& e) {
            EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::script);
            got_lua_err = true;
        }
        EXPECT_TRUE(got_lua_err);

        // WRONGTYPE does not contain "ERR", verifying ReplyError type dispatch.
        r.set("rl:{test}:wrongtype", "not_a_hash");
        RedisStore store{default_cfg()};
        const auto wrongtype = store.acquire("rl:{test}:wrongtype", tb_cfg());
        ASSERT_FALSE(wrongtype.has_value());
        EXPECT_EQ(wrongtype.error().kind, StoreErrorKind::script);
    }

    // 5. other: ClosedError mid-command / ProtoError / unknown Error.
    {
        const sw::redis::ClosedError e{"Failed to get reply: Server closed the connection, err: 3, errno: 0"};
        EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::other);
    }
    {
        const sw::redis::Error e{"some unknown condition"};
        EXPECT_EQ(RedisStore::classify_exception(e).kind, StoreErrorKind::other);
    }
}

// Zero/negative timeouts mean infinite in hiredis/redis++ and must be rejected.
TEST_F(RedisStoreTest, ConfigAndInputValidation) {
    {
        auto cfg = default_cfg();
        cfg.connect_timeout = 0ms;
        EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
    }
    {
        auto cfg = default_cfg();
        cfg.socket_timeout = 0ms;
        EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
    }
    {
        auto cfg = default_cfg();
        cfg.pool_wait_timeout = -5ms;
        EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
    }
    {
        auto cfg = default_cfg();
        cfg.pool_size = 0;
        EXPECT_THROW({ RedisStore s{cfg}; }, std::invalid_argument);
    }
    {
        auto cfg = default_cfg();
        cfg.lua_dir = "/nonexistent/lua/dir";
        EXPECT_THROW({ RedisStore s{cfg}; }, std::runtime_error);
    }

    RedisStore store{default_cfg()};
    EXPECT_FALSE(store.acquire("", tb_cfg()).has_value());
    EXPECT_FALSE(store.acquire("rl:{test}:bad", tb_cfg(0.0, 5.0)).has_value());
    EXPECT_FALSE(store.acquire("rl:{test}:bad", tb_cfg(10.0, 0.0)).has_value());
    EXPECT_FALSE(store.acquire("rl:{test}:bad", tb_cfg(10.0, 5.0, 0.0)).has_value());
    EXPECT_FALSE(store.acquire("rl:{test}:bad",
                               tb_cfg(std::numeric_limits<double>::quiet_NaN(), 5.0)).has_value());

    // Tiny positive rates (< 1e-6) must not truncate to "0.000000" in ARGV.
    const std::string tiny_key = "rl:{test}:tinyrate";
    const auto tiny_cfg = tb_cfg(1.0, 1e-7, 1.0);
    ASSERT_TRUE(store.acquire(tiny_key, tiny_cfg).has_value());
    const auto tiny_reject = store.acquire(tiny_key, tiny_cfg);
    ASSERT_TRUE(tiny_reject.has_value());
    EXPECT_FALSE(tiny_reject->allowed);
    EXPECT_GT(tiny_reject->retry_after_ms, 1'000'000LL);
}

TEST_F(RedisStoreTest, SubIntervalPollingDoesNotStarveRefill) {
    RedisStore store{default_cfg()};
    const std::string key = "rl:{test}:subinterval";
    // Capacity 1, rate 5 tokens/sec => 200ms per refill.
    const auto cfg = tb_cfg(1.0, 5.0, 1.0);

    const auto first = store.acquire(key, cfg);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(first->allowed);

    // Poll every 40ms (5x faster than refill period) up to 500ms; must refill and admit.
    bool refilled_and_admitted = false;
    const auto deadline = std::chrono::steady_clock::now() + 500ms;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(40ms);
        const auto attempt = store.acquire(key, cfg);
        ASSERT_TRUE(attempt.has_value()) << attempt.error().message;
        if (attempt->allowed) {
            refilled_and_admitted = true;
            break;
        }
        EXPECT_GT(attempt->retry_after_ms, 0);
        EXPECT_LE(attempt->retry_after_ms, 200);
    }
    EXPECT_TRUE(refilled_and_admitted)
        << "sub-interval polling starved token refill over 500ms";
}
