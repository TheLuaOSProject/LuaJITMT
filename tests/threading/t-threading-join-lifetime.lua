local th = require("threading")
local weak = setmetatable({}, {__mode = "v"})

local function join_results()
  local ready, go = th.channel(1), th.channel(1)
  local handle = th.spawn(function()
    local payload = {answer = 42}
    assert(ready:send(true))
    assert(go:recv(10))
    return function() return payload end, nil, th.current()
  end)
  assert(ready:recv(10))
  collectgarbage()
  assert(go:send(true))
  local ok, value, hole, self = handle:join(10)
  assert(ok and value().answer == 42 and hole == nil and self == handle)
  weak[1], weak[2], weak[3] = handle, value, value()
  value, self = nil, nil
  collectgarbage()
  local again, same, gap, owner = handle:join(10)
  assert(again and same == weak[2] and same() == weak[3])
  assert(gap == nil and owner == handle)
end

local function join_error()
  local handle = th.spawn(function() error({reason = "worker error"}) end)
  local ok, err = handle:join(10)
  assert(ok == false and err.reason == "worker error")
  local again, same = handle:join(0)
  assert(again == false and same == err)
  weak[4], weak[5] = handle, err
end

local function join_cycle()
  local qa, qb = th.channel(1), th.channel(1)
  local function receive(q) return (q:recv(10)) end
  local a, b = th.spawn(receive, qa), th.spawn(receive, qb)
  assert(qa:send(b) and qb:send(a))
  local oka, first = a:join(10)
  local okb, second = b:join(10)
  assert(oka and okb and first == b and second == a)
  weak[6], weak[7] = a, b
  b, first, second = nil, nil, nil
  collectgarbage()
  local ok, peer = a:join(0)
  assert(ok and peer == weak[7] and select(2, peer:join(0)) == a)
end

local function join_child()
  local handle = th.spawn(function()
    return th.current(), coroutine.running()
  end)
  local ok, self, child = handle:join(10)
  assert(ok and self == handle and type(child) == "thread")
  weak[8], weak[9] = handle, child
  self, child = nil, nil
  collectgarbage()
  local again, owner, co = handle:join(0)
  assert(again and owner == handle and co == weak[9])
end

join_results()
join_error()
join_cycle()
join_child()
-- A finalizable handle and its children can survive the finalization cycle.
for _ = 1, 3 do collectgarbage() end
for i = 1, 9 do assert(weak[i] == nil, "joined object retained at " .. i) end
print("t-threading-join-lifetime OK")
