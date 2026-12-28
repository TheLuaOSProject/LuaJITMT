local th = require("threading")
local n = 12000
local t = {}

-- Automatic cycles during insertion vary with heap and JIT pacing. The
-- C fixture counts barrier work at the publication site in one MARK phase.
for i = 1, n do
  t["newkey_barrier_" .. i] = i
end
local before = th.gcstats().worker_grey_drained
collectgarbage("collect")
local drained = th.gcstats().worker_grey_drained - before
assert(drained < 4096, "full GC drained one table traversal per key")
for i = 1, n do
  assert(t["newkey_barrier_" .. i] == i)
end
