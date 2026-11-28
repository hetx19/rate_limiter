-- Atomic token-bucket check using Redis TIME so replicas stay clock-aligned.
-- Returns { allowed, remaining_tokens, retry_after_ms } (see architecture.md ADR-3).

local key      = KEYS[1]
local capacity = tonumber(ARGV[1])
local rate     = tonumber(ARGV[2])
local cost     = tonumber(ARGV[3])
local ttl_ms   = tonumber(ARGV[4])

-- Redis TIME returns {seconds, microseconds}; convert to milliseconds.
local t        = redis.call('TIME')
local now_ms   = t[1] * 1000 + math.floor(t[2] / 1000)

-- Read just the two needed fields instead of unpacking HGETALL.
local stored_tokens = tonumber(redis.call('HGET', key, 'tokens'))
local stored_ts     = tonumber(redis.call('HGET', key, 'ts'))

local tokens
if stored_tokens == nil then
    tokens     = capacity
    stored_ts  = now_ms
else
    local elapsed_ms = now_ms - stored_ts
    if elapsed_ms < 0 then elapsed_ms = 0 end
    local refill = math.floor(elapsed_ms * rate / 1000)
    tokens = math.min(capacity, stored_tokens + refill)
end

local allowed, remaining, retry_after_ms

if tokens >= cost then
    tokens          = tokens - cost
    allowed         = 1
    remaining       = tokens
    retry_after_ms  = 0
else
    local deficit = cost - tokens
    retry_after_ms = math.ceil(deficit * 1000 / rate)
    allowed        = 0
    remaining      = tokens
end

-- Update ts alongside tokens so the next call measures from this refill point.
redis.call('HSET', key, 'tokens', tokens, 'ts', now_ms)
redis.call('PEXPIRE', key, ttl_ms)

return {allowed, remaining, retry_after_ms}
