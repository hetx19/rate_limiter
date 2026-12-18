#include "limit_config.hpp"
#include "redis_store.hpp"
#include "rls_service.hpp"

#include <grpcpp/grpcpp.h>
#include <grpcpp/resource_quota.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

int g_signal_write_fd = -1;

void on_shutdown_signal(int /*sig*/) {
  if (g_signal_write_fd >= 0) {
    const char byte = 1;
    // write() is async-signal-safe per POSIX; ignore partial/EAGAIN results.
    const auto ignored = ::write(g_signal_write_fd, &byte, 1);
    (void)ignored;
  }
}

struct CliOptions {
  std::string listen_addr = "0.0.0.0:8081";
  std::string config_path;
  std::string redis_host = "127.0.0.1";
  int redis_port = 6379;
  std::string lua_dir = "scripts/lua";
  int pool_size = 8;
  int connect_timeout_ms = 200;
  int socket_timeout_ms = 50;
  int pool_wait_timeout_ms = 30;
  int max_inflight = 64;
  int max_threads = 8;
  int shutdown_grace_ms = 2000;
};

int parse_int_arg(const char *flag, const char *val) {
  try {
    std::size_t pos = 0;
    const int parsed = std::stoi(val, &pos);
    if (val[pos] != '\0') {
      throw std::invalid_argument("trailing characters");
    }
    return parsed;
  } catch (const std::exception &) {
    throw std::invalid_argument(std::string{"invalid integer for "} + flag +
                                ": " + val);
  }
}

void print_usage(const char *prog) {
  std::cerr << "Usage: " << prog << " --config <rules.json> [options]\n"
            << "  --listen <host:port>            (default: 0.0.0.0:8081)\n"
            << "  --redis-host <host>             (default: 127.0.0.1)\n"
            << "  --redis-port <port>             (default: 6379)\n"
            << "  --redis-lua-dir <dir>           (default: scripts/lua)\n"
            << "  --redis-pool-size <n>           (default: 8)\n"
            << "  --redis-connect-timeout-ms <ms> (default: 200)\n"
            << "  --redis-socket-timeout-ms <ms>  (default: 50)\n"
            << "  --redis-pool-wait-ms <ms>       (default: 30)\n"
            << "  --max-inflight <n>              (default: 64)\n"
            << "  --threads <n>                   (default: 8)\n"
            << "  --shutdown-grace-ms <ms>        (default: 2000)\n";
}

CliOptions parse_args(int argc, char *argv[]) {
  CliOptions opts;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    auto next_val = [&](const char *flag) -> const char * {
      if (i + 1 >= argc) {
        throw std::invalid_argument(std::string{"missing value for "} + flag);
      }
      return argv[++i];
    };

    if (arg == "--help" || arg == "-h") {
      print_usage(argv[0]);
      std::exit(0);
    } else if (arg == "--listen") {
      opts.listen_addr = next_val("--listen");
    } else if (arg == "--config") {
      opts.config_path = next_val("--config");
    } else if (arg == "--redis-host") {
      opts.redis_host = next_val("--redis-host");
    } else if (arg == "--redis-port") {
      opts.redis_port = parse_int_arg("--redis-port", next_val("--redis-port"));
    } else if (arg == "--redis-lua-dir") {
      opts.lua_dir = next_val("--redis-lua-dir");
    } else if (arg == "--redis-pool-size") {
      opts.pool_size =
          parse_int_arg("--redis-pool-size", next_val("--redis-pool-size"));
    } else if (arg == "--redis-connect-timeout-ms") {
      opts.connect_timeout_ms =
          parse_int_arg("--redis-connect-timeout-ms",
                        next_val("--redis-connect-timeout-ms"));
    } else if (arg == "--redis-socket-timeout-ms") {
      opts.socket_timeout_ms =
          parse_int_arg("--redis-socket-timeout-ms",
                        next_val("--redis-socket-timeout-ms"));
    } else if (arg == "--redis-pool-wait-ms") {
      opts.pool_wait_timeout_ms = parse_int_arg(
          "--redis-pool-wait-ms", next_val("--redis-pool-wait-ms"));
    } else if (arg == "--max-inflight") {
      opts.max_inflight =
          parse_int_arg("--max-inflight", next_val("--max-inflight"));
    } else if (arg == "--threads") {
      opts.max_threads = parse_int_arg("--threads", next_val("--threads"));
    } else if (arg == "--shutdown-grace-ms") {
      opts.shutdown_grace_ms =
          parse_int_arg("--shutdown-grace-ms", next_val("--shutdown-grace-ms"));
    } else {
      throw std::invalid_argument(std::string{"unknown argument: "} +
                                  std::string{arg});
    }
  }

  if (opts.config_path.empty()) {
    throw std::invalid_argument{"--config <rules.json> is required"};
  }
  if (opts.max_threads <= 0) {
    throw std::invalid_argument{"--threads must be > 0"};
  }
  if (opts.shutdown_grace_ms <= 0) {
    throw std::invalid_argument{"--shutdown-grace-ms must be > 0"};
  }
  return opts;
}

} // namespace

int main(int argc, char *argv[]) {
  int signal_pipe[2] = {-1, -1};
  try {
    const CliOptions opts = parse_args(argc, argv);

    if (::pipe(signal_pipe) != 0) {
      std::cerr << "failed to create signal pipe\n";
      return 1;
    }
    const int flags = ::fcntl(signal_pipe[1], F_GETFL, 0);
    if (flags >= 0) {
      (void)::fcntl(signal_pipe[1], F_SETFL, flags | O_NONBLOCK);
    }
    g_signal_write_fd = signal_pipe[1];

    struct sigaction sa{};
    sa.sa_handler = &on_shutdown_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    if (::sigaction(SIGINT, &sa, nullptr) != 0 ||
        ::sigaction(SIGTERM, &sa, nullptr) != 0) {
      std::cerr << "failed to install signal handlers\n";
      ::close(signal_pipe[0]);
      ::close(signal_pipe[1]);
      return 1;
    }

    const rl::RuleRegistry rules = rl::RuleRegistry::from_file(opts.config_path);

    rl::RedisStoreConfig store_cfg;
    store_cfg.host = opts.redis_host;
    store_cfg.port = opts.redis_port;
    store_cfg.connect_timeout =
        std::chrono::milliseconds{opts.connect_timeout_ms};
    store_cfg.socket_timeout =
        std::chrono::milliseconds{opts.socket_timeout_ms};
    store_cfg.pool_wait_timeout =
        std::chrono::milliseconds{opts.pool_wait_timeout_ms};
    store_cfg.pool_size = opts.pool_size;
    store_cfg.lua_dir = opts.lua_dir;

    rl::RedisStore store{std::move(store_cfg)};

    rl::RlsServiceConfig svc_cfg;
    svc_cfg.max_inflight_requests = opts.max_inflight;
    svc_cfg.min_redis_budget = std::chrono::milliseconds{2};

    rl::RlsServiceImpl service{store, rules, svc_cfg};

    grpc::ResourceQuota quota{"rls_server_quota"};
    quota.SetMaxThreads(opts.max_threads);

    grpc::ServerBuilder builder;
    builder.SetResourceQuota(quota);
    builder.SetSyncServerOption(grpc::ServerBuilder::SyncServerOption::NUM_CQS,
                                1);
    builder.SetSyncServerOption(
        grpc::ServerBuilder::SyncServerOption::MIN_POLLERS, 1);
    builder.SetSyncServerOption(
        grpc::ServerBuilder::SyncServerOption::MAX_POLLERS, opts.max_threads);
    builder.AddListeningPort(opts.listen_addr,
                             grpc::InsecureServerCredentials());
    builder.RegisterService(&service);

    std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
    if (!server) {
      std::cerr << "failed to start gRPC server on " << opts.listen_addr
                << '\n';
      ::close(signal_pipe[0]);
      ::close(signal_pipe[1]);
      return 1;
    }

    std::cout << "ratelimiter listening on " << opts.listen_addr
              << " (rules=" << rules.size()
              << ", max_inflight=" << opts.max_inflight
              << ", max_threads=" << opts.max_threads << ")\n"
              << std::flush;

    char wake = 0;
    while (::read(signal_pipe[0], &wake, 1) < 0 && errno == EINTR) {
    }
    g_signal_write_fd = -1;
    ::close(signal_pipe[0]);
    ::close(signal_pipe[1]);

    std::cout << "shutdown signal received, draining in-flight RPCs...\n"
              << std::flush;

    const auto deadline = std::chrono::system_clock::now() +
                          std::chrono::milliseconds{opts.shutdown_grace_ms};
    server->Shutdown(deadline);
    server->Wait();
    return 0;
  } catch (const std::exception &e) {
    g_signal_write_fd = -1;
    if (signal_pipe[0] >= 0) ::close(signal_pipe[0]);
    if (signal_pipe[1] >= 0) ::close(signal_pipe[1]);
    std::cerr << "startup error: " << e.what() << '\n';
    return 1;
  }
}
