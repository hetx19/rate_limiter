# Distributed Rate Limiter

A C++20 rate-limiting service designed to operate behind Envoy Proxy, coordinating global admission state across distributed instances via Redis, backed by thread-safe local algorithms and deterministic failure degradation policies.

---

## Overview

Modern API gateways require distributed rate limiting to protect downstream services from degradation and enforce multi-tenant quotas. This project implements a high-performance backend adhering to Envoy's Rate Limit Service (RLS v3) gRPC protocol (`ShouldRateLimit`).

The architecture isolates algorithmic decision-making, state storage, and edge enforcement into decoupled layers:

- **Edge Enforcement (Envoy):** Extracts request descriptors (e.g., tenant ID, HTTP method, route), forwards admission queries to the rate limiter via gRPC with strict deadlines, and enforces HTTP 429 decisions.
- **Coordination Layer (Rate Limiter Service):** Stateless C++20 service instances mapping client descriptors to rate rules, executing atomic evaluation scripts, and driving failure degradation policies.
- **Storage Layer (Redis):** Maintains shared per-key state using single-roundtrip, atomic Lua scripts evaluated at the primary node.
- **Local Fallback:** In-process algorithms (`TokenBucket`, `SlidingWindow`, `GCRA`) providing bounded admission guarantees when Redis experiences connectivity loss or latency spikes.

```
Clients / Upstream
       │ HTTP / gRPC
       ▼
     Envoy (Rate Limit HTTP Filter)
       │ gRPC over HTTP/2 (RLS v3: ShouldRateLimit)
       ▼
Rate Limit Service (Stateless C++20 Nodes)
  ├── gRPC Handler
  ├── Degradation Controller (Circuit Breaker)
  ├── IRateLimitStore
  │     ├── RedisStore (Lua scripts via EVALSHA, connection pool)
  │     └── LocalStore (In-memory sharded buckets)
  └── Metrics Engine (/metrics Prometheus endpoint)
       │
       ▼
     Redis (Primary / Cluster)
```

---

## Architectural Principles and Guarantees

### Monotonic Time

All rate limiting interval calculations depend on steady time. The core algorithms strictly consume `std::chrono::steady_clock` via an injectable `rl::Clock` abstraction. Standard wall time (`system_clock`) is explicitly prohibited in limiter calculations to prevent interval corruption caused by NTP clock slews or daylight saving adjustments.

### Failure Degradation Policies

Strict global rate limiting across distributed nodes is impossible during a network partition between the limiter service and Redis. Rather than allowing unhandled failure modes, each rate limit rule explicitly defines its degradation behavior when Redis becomes unavailable:

- `FAIL_OPEN`: Accepts requests when the datastore is unreachable. Prioritizes upstream availability over downstream capacity protection.
- `FAIL_CLOSED`: Drops incoming requests on datastore failure. Prioritizes downstream service protection over caller availability.
- `LOCAL_BOUNDED`: Switches to an in-memory token bucket per instance. Admission is strictly bounded globally to `N_instances * per_instance_quota`.

### Timeout Nesting

To prevent cascading connection exhaustion, deadlines are strictly nested:

```
Envoy Route Timeout > Rate Limit Service Deadline > Redis Command Timeout
```

---

## Algorithms

| Algorithm                              | Complexity            | State per Key                              | Characteristics                                                                                                                          |
| -------------------------------------- | --------------------- | ------------------------------------------ | ---------------------------------------------------------------------------------------------------------------------------------------- |
| **Token Bucket**                       | O(1) time, O(1) space | `tokens`, `last_refill`                    | Accommodates short bursts up to bucket capacity `B` while bounding sustained throughput to refill rate `r`. Uses lazy refills on access. |
| **Sliding Window Counter**             | O(1) time, O(1) space | `prev_count`, `curr_count`, `window_start` | Smooths window edge bursts using weighted estimation across sliding interval boundaries without unbounded memory growth.                 |
| **GCRA (Generic Cell Rate Algorithm)** | O(1) time, O(1) space | `theoretical_arrival_time`                 | Virtual scheduling / leaky bucket variant that spaces requests smoothly. Amenable to single-word 64-bit atomic CAS implementations.      |

---

## Repository Layout

```
rate_limiter/
├── CMakeLists.txt              # Build configuration (C++20, warnings, sanitizers)
├── include/
│   └── rl/
│       ├── clock.hpp           # Clock interface, SteadyClock, FakeClock
│       ├── token_bucket.hpp    # Token bucket implementations
│       ├── sliding_window.hpp  # Sliding window counter implementation
│       └── store.hpp           # IRateLimitStore interface and status types
├── src/
│   ├── redis_store.cpp         # Connection pooling, EVALSHA dispatch, timeout handling
│   ├── local_store.cpp         # Concurrent sharded local cache
│   ├── degradation.cpp         # Circuit breaker and fallback orchestrator
│   ├── rls_service.cpp         # Envoy gRPC RLS v3 handler
│   └── main.cpp                # Application entrypoint
├── scripts/
│   └── lua/                    # Atomic Redis evaluation scripts
├── tests/
│   ├── CMakeLists.txt          # GoogleTest target registration
│   ├── clock_test.cpp          # Clock abstraction tests
│   ├── token_bucket_test.cpp   # Concurrency and invariant tests
│   └── integration/            # Redis and Envoy integration tests
└── docs/                       # Architecture, PRD, rules, and methodology
```

---

## Building and Testing

### Prerequisites

- CMake 3.22 or higher
- C++20-compliant compiler (Clang 16+ or GCC 12+)
- Ninja or GNU Make
- Git (for FetchContent dependencies)

### Standard Build

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

### ThreadSanitizer (TSan)

Used to detect data races in concurrent data structures and local fallback caches:

```bash
cmake -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DRL_SANITIZER=thread
cmake --build build-tsan
ctest --test-dir build-tsan --output-on-failure
```

### AddressSanitizer and UndefinedBehaviorSanitizer (ASan + UBSan)

Used for memory corruption, buffer overflow, and undefined behavior validation:

```bash
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DRL_SANITIZER=address,undefined
cmake --build build-asan
ctest --test-dir build-asan --output-on-failure
```

_Note: AddressSanitizer and ThreadSanitizer are mutually exclusive and must not be enabled within the same build directory._

---

## Verification and Testing Strategy

1. **Deterministic Time Injection:** All unit tests operate against `rl::FakeClock`. Advancing virtual time directly exercises refill invariants without `sleep_for` delays, eliminating test flakiness.
2. **Shared Timeline Testing:** `rl::FakeClock` instances share an underlying timeline via `std::shared_ptr`, verifying multi-threaded components observing a common time source.
3. **Property and Invariant Verification:** For any bucket with capacity `B` and refill rate `r`, total admissions over duration `T` are verified never to exceed `B + r * T`.
4. **Sanitizer Verification:** All components must compile cleanly with `-Wall -Wextra -Wpedantic` and pass TSan and ASan+UBSan test runs without diagnostics.

---

## Implementation Roadmap

- **Phase 0: Skeleton & Infrastructure (Completed)**
  - C++20 CMake build configuration, GoogleTest integration, sanitizer profiles.
  - Injectable `Clock`, `SteadyClock`, and shared-timeline `FakeClock`.
- **Phase 1: Local In-Memory Rate Limiters**
  - Mutex-guarded `TokenBucket` with lazy refill.
  - Atomic/GCRA single-word variant and concurrency validation under TSan.
- **Phase 2: Sliding Window Limiter**
  - Sliding window log vs. weighted counter comparative implementations.
- **Phase 3: Redis Integration via Atomic Lua**
  - O(1) Lua scripts eliminating client-side GET/compute/SET race conditions.
- **Phase 4: C++ Redis Client & Connection Pool**
  - `IRateLimitStore` implementation, connection pooling, and error taxonomy.
- **Phase 5: Envoy RLS v3 Integration**
  - gRPC service implementing `ShouldRateLimit`.
- **Phase 6: Observability**
  - Prometheus metrics (`rl_requests_total`, `rl_admissions_total`, `rl_redis_latency_seconds`).
- **Phase 7: End-to-End Orchestration**
  - Docker Compose deployment uniting Envoy, rate limiter nodes, Redis, and Prometheus.
- **Phase 8: Degradation Controller**
  - Automated circuit breaking and `LOCAL_BOUNDED` fallback under simulated network partitions.
- **Phase 9: Open-Loop Benchmarking**
  - Constant-arrival load generation measuring throughput and latency distributions.

---
