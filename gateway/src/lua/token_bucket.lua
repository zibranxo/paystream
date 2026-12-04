-- KEYS[1] = rl:{api_key_id}
-- ARGV[1] = capacity (burst)
-- ARGV[2] = refill_rate_per_sec
-- ARGV[3] = tokens_requested (1)
local t = redis.call('TIME')
local now_ms = tonumber(t[1]) * 1000 + math.floor(tonumber(t[2]) / 1000)

local capacity = tonumber(ARGV[1])
local rate = tonumber(ARGV[2])
local requested = tonumber(ARGV[3])

local data = redis.call('HMGET', KEYS[1], 'tokens', 'last_ms')
local tokens = tonumber(data[1])
local last_ms = tonumber(data[2])

if tokens == nil or last_ms == nil then
    tokens = capacity
    last_ms = now_ms
else
    local elapsed_sec = math.max(0, (now_ms - last_ms) / 1000.0)
    tokens = math.min(capacity, tokens + elapsed_sec * rate)
    last_ms = now_ms
end

local allowed = 0
local retry_after_ms = 0
if tokens >= requested then
    tokens = tokens - requested
    allowed = 1
else
    retry_after_ms = math.ceil(((requested - tokens) / rate) * 1000)
end

local ttl_sec = math.max(60, math.ceil((capacity / rate) * 2))
redis.call('HMSET', KEYS[1], 'tokens', tostring(tokens), 'last_ms', tostring(last_ms))
redis.call('EXPIRE', KEYS[1], ttl_sec)

return {allowed, math.floor(tokens), retry_after_ms}
