-- Atomic two-bucket sliding window approximation using Redis TIME.
-- Bounds over-admission error to `limit` with O(1) state (see docs/algorithms.md).

local key       = KEYS[1]
local limit     = tonumber(ARGV[1])
local window_ms = tonumber(ARGV[2])
local cost      = tonumber(ARGV[3])
local ttl_ms    = tonumber(ARGV[4])

local t      = redis.call('TIME')
local now_ms = t[1] * 1000 + math.floor(t[2] / 1000)

local prev      = tonumber(redis.call('HGET', key, 'prev'))      or 0
local curr      = tonumber(redis.call('HGET', key, 'curr'))      or 0
local win_start = tonumber(redis.call('HGET', key, 'win_start')) or now_ms

local elapsed = now_ms - win_start
if elapsed < 0 then elapsed = 0 end

if elapsed >= 2 * window_ms then
    -- Two or more windows elapsed; discard stale counters.
    prev      = 0
    curr      = 0
    win_start = now_ms
    elapsed   = 0
elseif elapsed >= window_ms then
    -- Roll current bucket into previous and advance one window.
    prev      = curr
    curr      = 0
    win_start = win_start + window_ms
    elapsed   = now_ms - win_start
    if elapsed < 0 then elapsed = 0 end
end

-- Share of the prior bucket still overlapping [now - window_ms, now].
local weight   = 1.0 - elapsed / window_ms
if weight < 0 then weight = 0 end

local estimate = math.floor(prev * weight) + curr

local allowed, retry_after_ms, remaining

if estimate + cost <= limit then
    curr           = curr + cost
    allowed        = 1
    remaining      = limit - (estimate + cost)
    retry_after_ms = 0
else
    allowed   = 0
    remaining = limit - estimate
    if remaining < 0 then remaining = 0 end
    -- Wait until the window rolls enough for the previous bucket to expire.
    retry_after_ms = math.ceil(window_ms - elapsed)
    if retry_after_ms < 0 then retry_after_ms = 0 end
end

redis.call('HSET', key, 'prev', prev, 'curr', curr, 'win_start', win_start)
redis.call('PEXPIRE', key, ttl_ms)

return {allowed, remaining, retry_after_ms}
