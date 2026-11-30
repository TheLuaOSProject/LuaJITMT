local profile = require("jit.profile")
local threading = require("threading")

local function dump_worker(byte, width, ready, start)
  local format = byte:rep(width)
  local co = coroutine.create(function() coroutine.yield() end)
  assert(coroutine.resume(co))
  assert(ready:send(true, 10))
  assert(start:recv(10))
  for i = 1, 1200 do
    local result
    if i % 2 == 0 then
      result = profile.dumpstack(co, format, 1)
    else
      result = profile.dumpstack(format, 1)
    end
    assert(result == format, "wrong stack dump at iteration "..i)
  end
  return width
end

for _, collectors in ipairs({0, 2}) do
  threading.gcworkers(collectors)
  local ready, start = threading.channel(2), threading.channel(2)
  local a = assert(threading.spawn(dump_worker, "A", 129, ready, start))
  local b = assert(threading.spawn(dump_worker, "B", 769, ready, start))
  assert(ready:recv(10) and ready:recv(10))
  profile.start(collectors == 0 and "fi1000000" or "li1000000", function() end)
  assert(start:send(true, 10) and start:send(true, 10))
  for _ = 1, 64 do assert(profile.dumpstack("C", 1) == "C") end
  profile.stop()
  local ok, v = a:join(20)
  assert(ok and v == 129, v)
  ok, v = b:join(20)
  assert(ok and v == 769, v)
end
threading.gcworkers(0)
assert(profile.dumpstack("A", 0) == "")
-- Prebuild formats while GC is stopped, so string creation inside dumpstack
-- can deliver a finalizer which takes another dump on the same worker.
local formats, nested = {}, false
collectgarbage("collect")
collectgarbage("stop")
for i = 1, 8192 do formats[i] = "A"..i.."Z|" end
do
  local ud = newproxy(true)
  getmetatable(ud).__gc = function()
    assert(profile.dumpstack("INNER", 1) == "INNER")
    for i = 2, 32 do
      local info = debug.getinfo(i, "f")
      if not info then break end
      if info.func == profile.dumpstack then nested = true; break end
    end
  end
end
collectgarbage("restart")
for i = 1, #formats do
  local value = profile.dumpstack(formats[i], 1)
  if nested then
    assert(value == formats[i]:sub(1, -3))
    break
  end
end
assert(nested, "expected a finalizer inside dumpstack")
print("t-profile-stackdump OK")
