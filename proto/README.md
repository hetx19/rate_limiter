# Envoy RLS v3 Protobuf Definitions

This directory contains trimmed, wire-compatible copies of Envoy's Rate Limit Service (RLS v3) protobuf definitions (`envoy/service/ratelimit/v3/rls.proto` and `envoy/extensions/common/ratelimit/v3/ratelimit.proto`), as specified in `docs/phases.md`.

## Why Trimmed

Importing Envoy's full `data-plane-api` repository pulls in `validate`, `udpa`, `xds`, and `cel` transitive proto dependencies. Keeping only the fields used by `ShouldRateLimit` while preserving exact package names, service/message names, enum values, and field numbers guarantees protobuf wire compatibility with Envoy Proxy without heavy external proto dependency trees.

## Preserved Wire Numbers

- `envoy.extensions.common.ratelimit.v3.RateLimitDescriptor`: `entries = 1` (`Entry.key = 1`, `Entry.value = 2`), `hits_addend = 3`.
- `envoy.service.ratelimit.v3.RateLimitRequest`: `domain = 1`, `descriptors = 2`, `hits_addend = 3`.
- `envoy.service.ratelimit.v3.RateLimitResponse`: `overall_code = 1`, `statuses = 2`; `Code` (`UNKNOWN = 0`, `OK = 1`, `OVER_LIMIT = 2`); `DescriptorStatus` (`code = 1`, `current_limit = 2`, `limit_remaining = 3`, `duration_until_reset = 4`); `RateLimit` (`requests_per_unit = 1`, `unit = 2`, `name = 3`).
