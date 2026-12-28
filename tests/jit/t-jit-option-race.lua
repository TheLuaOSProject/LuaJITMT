local th = require("threading")
local util = require("jit.util")

local function work(seed, n)
  local sum = 0
  for i = 1, n do
    local a, b = seed + i, i * 2
    sum = sum + a + b
  end
  return sum
end

local function run(id, count, ready, start)
  if ready then
    assert(ready:send(id, 10))
    assert(start:recv(10))
  end
  for i = 1, count do
    if jit.os == "Linux" and jit.arch == "x64" then
      if (i + id) % 23 == 0 then jit.off() end
      if (i + id) % 23 == 1 then jit.on() end
    end
    -- Toggle optimization passes and thresholds while another thread can
    -- be recording, emitting, or executing this same function.
    if (i + id) % 2 == 0 then
      jit.opt.start("3", "hotloop=2", "hotexit=2", "loopunroll=4")
    else
      jit.opt.start("1", "-sink", "hotloop=5", "hotexit=4", "loopunroll=8")
    end
    local seed, n = id * 10000 + i, 32 + i % 16
    assert(work(seed, n) == n * seed + 3 * n * (n + 1) / 2)
  end
  return id
end

jit.off(run)
jit.flush()
local workers, count = {}, 500
local ready, start = th.channel(3), th.channel(3)
for id = 1, 3 do workers[id] = th.spawn(run, id, count, ready, start) end
for _ = 1, 3 do assert(ready:recv(10)) end
for _ = 1, 3 do assert(start:send(true, 10)) end
run(0, count)
for id, worker in ipairs(workers) do
  local ok, result = worker:join(30)
  assert(ok and result == id, tostring(result))
end
-- Exercise a traceable loop with one last uncontended reset.
jit.on()
jit.opt.start("3", "hotloop=1")
for i = 1, 32 do assert(work(i, 32) == 32 * i + 1584) end
assert(util.traceinfo(1))
print("concurrent JIT option updates passed")
