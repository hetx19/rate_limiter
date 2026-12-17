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
if stored_tokens == nil or stored_ts == nil then
    tokens    = capacity
    stored_ts = now_ms
else
    if now_ms < stored_ts then
        -- Clock stepped backward (Redis TIME is wall clock); re-anchor so the bucket cannot freeze.
        stored_ts = now_ms
    end
    local elapsed_ms = now_ms - stored_ts
    local refill     = math.floor(elapsed_ms * rate / 1000)
    if stored_tokens + refill >= capacity then
        tokens    = capacity
        stored_ts = now_ms
    elseif refill > 0 then
        tokens    = stored_tokens + refill
        -- Advance ts only by the credited whole-token time so sub-interval polls keep elapsed progress.
        stored_ts = stored_ts + math.floor(refill * 1000 / rate)
        if stored_ts > now_ms then stored_ts = now_ms end
    else
        tokens    = stored_tokens
    end
end

local allowed, remaining, retry_after_ms

if tokens >= cost then
    tokens          = tokens - cost
    allowed         = 1
    remaining       = math.floor(tokens)
    retry_after_ms  = 0
else
    local deficit      = cost - tokens
    local remainder_ms = now_ms - stored_ts
    if remainder_ms < 0 then remainder_ms = 0 end
    retry_after_ms = math.ceil(deficit * 1000 / rate) - remainder_ms
    if retry_after_ms < 1 then retry_after_ms = 1 end
    allowed        = 0
    remaining      = math.floor(tokens)
end

-- Update ts alongside tokens so the next call measures from this refill point.
redis.call('HSET', key, 'tokens', tokens, 'ts', stored_ts)
redis.call('PEXPIRE', key, ttl_ms)

return {allowed, remaining, retry_after_ms}
