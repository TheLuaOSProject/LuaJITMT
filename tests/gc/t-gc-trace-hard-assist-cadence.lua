local th = require("threading")
assert(jit and jit.status())
jit.opt.start("hotloop=1", "hotexit=1", "-sink")

local function run(n)
  local s = 0
  local i = 1
  while i <= n do
    local x = i
    local function f() x = x + 1; return x end
    s = s + f()
    i = i + 1
  end
  return s
end

run(1000)

collectgarbage("collect")
local before = th.gcstats()
local result = run(100000)
local after = th.gcstats()
assert(result == 5000150000)
local allocated = after.alloc_total_bytes - before.alloc_total_bytes
local assists = after.assist_runs - before.assist_runs
assert(allocated > 4 * 1024 * 1024, allocated)
assert(assists <= 64, assists)
print("assist_delta=" .. assists .. " allocated=" .. allocated)

local unique_seed = 0

local function unique_keys(n)
  unique_seed = unique_seed + 1
  local prefix = "trace_unique_" .. unique_seed .. "_"
  local t = {}
  local i = 1
  while i <= n do
    t[prefix .. i] = i
    i = i + 1
  end
  return t, prefix
end

unique_keys(1000)

collectgarbage("collect")
local before_unique = th.gcstats()
local keep, prefix = unique_keys(40000)
local after_unique = th.gcstats()
assert(keep[prefix .. 40000] == 40000)
local worker_delta = after_unique.worker_runs - before_unique.worker_runs
local major_root_delta = after_unique.major_root_scans - before_unique.major_root_scans
assert(worker_delta <= 160, worker_delta)
assert(major_root_delta <= 32, major_root_delta)
print("unique_worker_delta=" .. worker_delta ..
      " unique_major_root_delta=" .. major_root_delta)

collectgarbage("collect")
collectgarbage("stop")
assert(collectgarbage("isrunning") == false)
local before_stopped = th.gcstats()
local stopped_keep, stopped_prefix = unique_keys(40000)
local after_stopped = th.gcstats()
assert(stopped_keep[stopped_prefix .. 40000] == 40000)
local stopped_cycles = after_stopped.cycle_requests - before_stopped.cycle_requests
local stopped_roots = after_stopped.major_root_scans - before_stopped.major_root_scans
assert(stopped_cycles == 0, stopped_cycles)
assert(stopped_roots == 0, stopped_roots)
collectgarbage("restart")
print("stopped_cycle_delta=" .. stopped_cycles ..
      " stopped_major_root_delta=" .. stopped_roots)
