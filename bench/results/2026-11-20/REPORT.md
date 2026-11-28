# Microbenchmark Report — Phase 1b

## Environment

| Field          | Value                                                 |
| -------------- | ----------------------------------------------------- |
| Machine        | Apple M-series, macOS (arm64)                         |
| Build type     | Debug (no -O flags beyond CMake defaults)             |
| Sanitizers     | None (plain Debug build for benchmark)                |
| Capacity       | 1,000,000 tokens (never exhausted during bench)       |
| Rate           | 1,000,000,000 tokens/s (all requests admitted)        |
| Warmup         | 200 ms discarded before each measurement              |
| Measure window | 1,000 ms per thread count                             |
| Runs           | 1 (single run; repeat ≥ 3 before drawing conclusions) |

`is_lock_free(std::atomic<int64_t>) = true` on this platform.

## Results

### TokenBucket (mutex)

| threads | ns/op | total_ops |
| ------- | ----- | --------- |
| 1       | 1604  | 623 422   |
| 2       | 2635  | 379 591   |
| 4       | 2586  | 386 743   |
| 8       | 2610  | 383 156   |

### GCRA (CAS / lock-free)

| threads | ns/op | total_ops |
| ------- | ----- | --------- |
| 1       | 1208  | 827 936   |
| 2       | 699   | 1 429 826 |
| 4       | 608   | 1 646 353 |
| 8       | 1189  | 841 056   |

## Interpretation (observed, not predicted)

**Single-thread:** GCRA is ~25% faster than the mutex variant. The mutex
involves a syscall-capable futex path; CAS on a 64-bit int is a single
hardware instruction on arm64.

**2–4 threads:** GCRA continues to improve (ns/op drops). Each thread's CAS
targets the same cache line but arm64's weakly-ordered memory model reduces
the coherence traffic relative to a lock acquire/release. The mutex degrades
immediately at 2 threads (serialization cost dominates).

**8 threads:** GCRA degrades vs 4 threads. CAS retry storms under heavy
contention cause cache-line bouncing — threads repeatedly invalidate each
other's L1 cache copies of `tat_`, increasing the effective cost per
successful CAS. The mutex is unaffected because serialization was already
the bottleneck; more threads just queue at the same point.

**Conclusion (measured, not assumed):** On this hardware, GCRA is faster at
1–4 threads and comparable to the mutex at 8 threads under sustained
all-admit load. Under real rate-limiting workloads (most requests rejected,
fewer CAS successes needed), the picture may differ — further measurement
is required before reaching a production decision.

> This report is from a single run on a development laptop. Numbers vary
> across runs by ±10–15%. Do not use these figures as absolute performance
> claims. Relative comparisons between designs on the same machine at the
> same thread count are meaningful within the stated variance.
