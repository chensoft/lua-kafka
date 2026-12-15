-- Needs librdkafka and an unreachable broker; run from the repository root:
--   lua5.4 test/failed_messages.lua   (with kafka.so on LUA_CPATH)
local kafka = require("kafka")

local PASS, FAIL = 0, 0
local function check(name, cond, msg)
  if cond then PASS = PASS + 1; print("  [PASS] " .. name)
  else FAIL = FAIL + 1; print("  [FAIL] " .. name .. " -- " .. tostring(msg)) end
end

local function producer(extra)
  local cfg = {
    ["bootstrap.servers"] = "unreachable.invalid:9092",
    ["message.timeout.ms"] = "500",
    ["queue.buffering.max.messages"] = "100000",
  }
  for k, v in pairs(extra or {}) do cfg[k] = v end
  return assert(kafka.producer(cfg))
end

print("== F-1: tagged and untagged failures are retained and drained")
do
  local p = producer()
  assert(p:produce("tt", "p1", "tag-1"))
  assert(p:produce("tt", "p2", "tag-2"))
  assert(p:produce("tt", "raw-payload"))
  p:flush(10000)
  local failed = p:failed_messages()
  check("F-1a: three failures retained", #failed == 3, #failed)
  local by_tag = {}
  for _, m in ipairs(failed) do by_tag[m.tag or "none"] = m end
  check("F-1b: tag returned with its topic", by_tag["tag-1"] and by_tag["tag-1"].topic == "tt", "")
  check("F-1c: error text returned", by_tag["tag-2"] and by_tag["tag-2"].err ~= nil, "")
  check("F-1d: untagged message keeps its payload", by_tag["none"] and by_tag["none"].payload == "raw-payload", "")
  check("F-1e: a tagged message does not carry the payload", by_tag["tag-1"].payload == nil, "")
  check("F-1f: second call returns nothing", #p:failed_messages() == 0, "")
  check("F-1g: delivery_failures still counts all three", p:delivery_failures() == 3, "")
  check("F-1h: delivery_failures drains", p:delivery_failures() == 0, "")
  p:close()
end

print("== F-2: max limits one call, the rest stays")
do
  local p = producer()
  for i = 1, 5 do assert(p:produce("tt", "x", "t" .. i)) end
  p:flush(10000)
  check("F-2a: max=2 returns 2", #p:failed_messages(2) == 2, "")
  check("F-2b: the remaining 3 are still there", #p:failed_messages() == 3, "")
  p:close()
end

print("== F-3: the retained list is bounded and overflow is counted")
do
  local p = producer()
  for i = 1, 20005 do assert(p:produce("tt", "x", "t" .. i)) end
  p:flush(30000)
  check("F-3a: 20000 retained", #p:failed_messages() == 20000, "")
  check("F-3b: 5 overflowed", p:failed_overflow() == 5, "")
  check("F-3c: overflow resets", p:failed_overflow() == 0, "")
  check("F-3d: every failure was still counted", p:delivery_failures() == 20005, "")
  p:close()
end

print("== F-4: closing with messages still in flight does not crash")
do
  local p = producer({["message.timeout.ms"] = "60000"})
  for i = 1, 50 do assert(p:produce("tt", "x", "t" .. i)) end
  p:close()
  check("F-4a: closed", true, "")
end

print("== F-5: purge() fails queued messages at once, so they are retained before close()")
do
  local p = producer({["message.timeout.ms"] = "60000"})
  for i = 1, 50 do assert(p:produce("tt", "x", "t" .. i)) end
  p:flush(200)
  check("F-5a: nothing has failed yet", #p:failed_messages() == 0, "")
  check("F-5b: purge() succeeds", p:purge() == true, "")
  local failed = p:failed_messages()
  check("F-5c: all 50 are retained with their tags", #failed == 50 and failed[1].tag ~= nil, #failed)
  check("F-5d: all 50 are counted", p:delivery_failures() == 50, "")
  p:close()
end

print(string.format("Results: %d passed, %d failed", PASS, FAIL))
os.exit(FAIL == 0 and 0 or 1)
