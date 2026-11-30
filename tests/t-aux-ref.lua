local function serial(t)
  local ids, used = {}, {}
  assert(newref(t, nil) == -1)
  unref(t, -1)
  unref(t, -2)
  for i = 1, 1025 do
    local id = newref(t, i)
    assert(id > 0 and not used[id])
    ids[i], used[id] = id, true
  end
  for i, id in ipairs(ids) do
    assert(getref(t, id) == i)
    unref(t, id)
  end
end
serial({})
serial(nil) -- registry pseudo-index

local weak = setmetatable({}, {__mode = "v"})
do
  local t, v = {}, {}
  weak[1], weak[2] = t, v
  local id = newref(t, v)
  unref(t, id)
  local active = newref(t, v)
  assert(getref(t, active) == v)
end
collectgarbage()
collectgarbage()
assert(next(weak) == nil)
-- A private reference directory must allow the target's weak values to clear.
local refs = setmetatable({}, {__mode = "v"})
local id = newref(refs, {})
collectgarbage()
collectgarbage()
assert(getref(refs, id) == nil)
unref(refs, id)

if not concurrent then return end

local th = require("threading")
local function cohort(t, old)
  local workers, count = 4, 96
  local ready, go = th.channel(workers), th.channel(workers)
  local function allocate(worker, previous)
    local ids = {}
    assert(ready:send(true, 10) and go:recv(10))
    for i = 1, count do
      if previous and i % 2 == 1 then
        ids[i] = previous[i]
      else
        if previous then unref(t, previous[i]) end
        local val = i % 4 == 0 and "shared value" or 1000 * worker + i
        ids[i] = newref(t, val)
      end
    end
    return ids
  end
  local threads, result, used = {}, {}, {}
  for w = 1, workers do threads[w] = assert(th.spawn(allocate, w, old and old[w])) end
  for w = 1, workers do assert(ready:recv(10)) end
  for w = 1, workers do assert(go:send(true, 10)) end
  for w = 1, workers do
    local ok, ids = threads[w]:join(30)
    assert(ok, ids)
    result[w] = ids
  end
  for w, ids in ipairs(result) do
    assert(#ids == count)
    for i, id in ipairs(ids) do
      assert(id > 0 and not used[id], "duplicate live reference " .. id)
      used[id] = true
      assert(getref(t, id) == (i % 4 == 0 and "shared value" or 1000 * w + i),
             "wrong value for reference " .. id)
    end
  end
  return result
end

local function shared(t)
  local ids = cohort(t)
  collectgarbage()
  ids = cohort(t, ids)
  for _, row in ipairs(ids) do
    for _, id in ipairs(row) do unref(t, id) end
  end
end
for _, collectors in ipairs({0, 2}) do
  th.gcworkers(collectors)
  shared({})
  shared(nil)
end
th.gcworkers(0)
