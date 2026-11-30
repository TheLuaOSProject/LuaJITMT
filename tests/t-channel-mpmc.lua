local th = require("threading")

local function produce(q, producer, count)
  for i = 1, count do
    local id = (producer - 1) * count + i
    assert(q:send({id, "message-" .. id}))
  end
end

local function consume(q, count)
  local received = {}
  for i = 1, count do
    local message, ok = q:recv()
    assert(ok and message[2] == "message-" .. message[1])
    received[i] = message[1]
    if i % 64 == 0 then collectgarbage() end
  end
  return received
end

for capacity = 0, 1 do
  local ch = th.channel(capacity)
  local count, workers = 128, 4
  local writers, readers, seen = {}, {}, {}
  for i = 1, workers do readers[i] = th.spawn(consume, ch, count) end
  for i = 1, workers do writers[i] = th.spawn(produce, ch, i, count) end
  for i = 1, workers do assert(writers[i]:join()) end
  for i = 1, workers do
    local ok, received = readers[i]:join()
    assert(ok, received)
    for j = 1, count do
      local id = received[j]
      assert(id >= 1 and id <= count * workers and not seen[id])
      seen[id] = true
    end
  end
  ch:close()
end
print("t-channel-mpmc OK")
