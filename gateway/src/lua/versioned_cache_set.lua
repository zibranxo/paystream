-- KEYS[1] = pay:v1:{merchant_id}:{payment_id}
-- ARGV[1] = incoming_version (integer)
-- ARGV[2] = payload_json
-- ARGV[3] = ttl_seconds
local current_ver = tonumber(redis.call('HGET', KEYS[1], 'version'))
local incoming_ver = tonumber(ARGV[1])

if current_ver == nil or incoming_ver >= current_ver then
    redis.call('HMSET', KEYS[1], 'version', incoming_ver, 'payload', ARGV[2])
    redis.call('EXPIRE', KEYS[1], tonumber(ARGV[3]))
    return 1
end
return 0
