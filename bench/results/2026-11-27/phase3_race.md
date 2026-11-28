# Phase 3 Race Demonstration Results

**Date:** 2026-11-27  
**Platform:** macOS arm64, Apple Silicon  
**Redis:** 7.2.7-alpine (Docker, linux/arm64 image, port 6379)  
**redis-cli:** 7.2.7 (Homebrew)

## Parameters

| Parameter           | Value                   |
| ------------------- | ----------------------- |
| capacity (B)        | 10 tokens               |
| rate (r)            | 5 tokens/s              |
| cost per request    | 1 token                 |
| parallel clients    | 16                      |
| requests per client | 20 (total 320 attempts) |

## Run 1

| Variant               | Admitted | Limit / Bound         | Result                |
| --------------------- | -------- | --------------------- | --------------------- |
| Naive GET/compute/SET | **77**   | capacity = 10         | over-admitted by 7.7x |
| Lua EVALSHA           | **10**   | B+r*T = 10 + 5*1 = 15 | PASS                  |

## Run 2 (re-run to verify reproducibility)

| Variant               | Admitted | Limit / Bound         | Result                |
| --------------------- | -------- | --------------------- | --------------------- |
| Naive GET/compute/SET | **64**   | capacity = 10         | over-admitted by 6.4x |
| Lua EVALSHA           | **10**   | B+r*T = 10 + 5*1 = 15 | PASS                  |

## Sliding-window counter script (manual verification)

Sequential calls to `sliding_window_counter.lua`, limit=3, window=10000ms:

| Call | Returned (allowed, remaining, retry_ms) | Interpretation                      |
| ---- | --------------------------------------- | ----------------------------------- |
| 1    | 1, 2, 0                                 | admitted, 2 remaining               |
| 2    | 1, 1, 0                                 | admitted, 1 remaining               |
| 3    | 1, 0, 0                                 | admitted, 0 remaining (bucket full) |
| 4    | 0, 0, 9978                              | rejected; retry in ~10s             |
| 5    | 0, 0, 9972                              | rejected; retry in ~10s             |

PTTL on key after calls: 19994ms (TTL = 2\*window_ms = 20000ms, correctly set).

## TTL verification

After both runs the Lua key had PTTL ~59925ms (TTL_MS=60000, slightly elapsed).  
Result: not -1 (no expiry) and not -2 (key missing) — TTL is correctly set by PEXPIRE in the script.

## Interpretation

The naive variant over-admits because all 16 clients can read the same token count
concurrently between HGET and HSET. Under 16 clients each firing 20 requests against
a capacity-10 bucket, the race multiplied effective capacity by 6-8x across two runs.

The Lua variant never exceeded the capacity. The 10-token bucket started full, admitted
exactly 10 requests in the first refill period, and the test completed within ~1s so
the bound B+r*T = 10+5*1 = 15 was satisfied with margin.

Script SHA1 (token_bucket.lua): `1d13c699170466089d9c35274a56297e1d74838d`
