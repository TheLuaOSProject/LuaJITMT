local th = require("threading")
assert(jit and jit.status())

local function churn(n)
  local t = {}
  for i = 1, n do t["fullgc_smr_" .. i] = i end
end

collectgarbage("collect")
local before = th.gcstats()
churn(20000)
for _ = 1, 5 do collectgarbage("collect") end
local after = th.gcstats()
local reclaim_runs = after.smr_reclaim_runs - before.smr_reclaim_runs
local reclaimed = after.smr_reclaimed - before.smr_reclaimed
local major_cycles = after.major_cycle_starts - before.major_cycle_starts
assert(major_cycles >= 5, "full GC did not run GC2 major cycles")
if reclaimed > 0 then
  assert(reclaim_runs > 0, "full GC reclaimed without a reclaim drain")
  local before_flush_kb = collectgarbage("count")
  jit.flush()
  local after_flush_kb = collectgarbage("count")
  assert(before_flush_kb - after_flush_kb < 512,
         "SMR-retired tables were left for a later safepoint")
end

print("smr_reclaimed_delta=" .. reclaimed .. " reclaim_runs_delta=" .. reclaim_runs)
