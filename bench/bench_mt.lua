-- bench_mt.lua — multi-thread scaling benchmarks for LuaJIT-MT.
-- Measure wall time from the first worker release through the last join.
--
-- Usage: luajit bench_mt.lua [nthreads] [filter]
-- Prints ops/s total and per-thread; run with 1,2,4,8 to plot scaling.
-- Run on separate physical cores to measure scaling.

local th = require("threading")
local wall = assert(th.now, "bench_mt.lua requires threading.now()")
local floor = math.floor
local getenv = os.getenv

local NT = tonumber(arg and arg[1] or th.cpucount())
assert(NT and NT >= 1 and NT < math.huge and NT == floor(NT),
       "expected a positive integer thread count")
local filter = arg and arg[2]
local matched = false
local scale = tonumber(getenv("BENCH_SCALE") or "1")
assert(scale and scale > 0 and scale < math.huge, "expected a positive BENCH_SCALE")
local gc_stat_keys = {
  "cycle_starts",
  "major_cycle_starts",
  "minor_cycle_requests",
  "minor_cycle_starts",
  "cycle_sweep_minor",
  "cycle_roots_minor",
  "minor_sweep_deferred",
  "minor_sweep_arenas",
  "minor_roots_deferred",
  "major_root_scans",
  "minor_root_scans",
  "minor_survival_pct",
  "minor_survival_major_requests",
  "cycle_alloc_bytes",
  "remembered_barriers",
  "remembered_drained",
  "remembered_filtered",
  "remembered_overflows",
  "poll_ack_samples",
  "poll_ack_latency_max_ns",
  "assist_runs",
  "worker_runs",
  "worker_idle_declares",
  "worker_busy_retries",
  "worker_wakes",
  "worker_parks",
  "worker_async_progress",
  "sweep_owner_runs",
  "sweep_live_updates",
  "live_estimate",
  "weak_clear_tables",
  "weak_keys_marked",
  "weak_bridge_skipped",
  "weak_bridge_fallbacks",
  "weak_bridge_backfills",
  "finalizer_queued",
  "finalizer_mpsc_drained",
  "finalizer_spawn_deferrals",
  "finreg_cdata_sweep_queued",
}

local function snapshot_gc_stats()
  local ok, stats = pcall(th.gcstats)
  if ok and type(stats) == "table" then return stats end
  return nil
end

local function bucket_upper_ns(i)
  local upper = 1
  for _ = 2, i do upper = upper * 2 + 1 end
  return upper
end

local function poll_ack_p99_delta(before, after)
  local buckets = after and after.poll_ack_latency_buckets
  if type(buckets) ~= "table" then return nil, 0 end
  local prev = before and before.poll_ack_latency_buckets or {}
  local deltas = {}
  local total = 0
  for i = 1, #buckets do
    local d = (tonumber(buckets[i]) or 0) - (tonumber(prev[i]) or 0)
    if d < 0 then d = 0 end
    deltas[i] = d
    total = total + d
  end
  if total == 0 then return nil, 0 end
  local target = math.ceil(total * 0.99)
  local seen = 0
  for i = 1, #deltas do
    seen = seen + deltas[i]
    if seen >= target then return bucket_upper_ns(i), total end
  end
  return bucket_upper_ns(#deltas), total
end

local function print_gc_stats()
  local stats = snapshot_gc_stats()
  if stats then
    local out = { "GC stats:" }
    for i = 1, #gc_stat_keys do
      local k = gc_stat_keys[i]
      out[#out+1] = k .. "=" .. tostring(stats[k])
    end
    local p99, samples = poll_ack_p99_delta(nil, stats)
    out[#out+1] = "poll_ack_p99_ns=" .. tostring(p99 or "n/a")
    out[#out+1] = "poll_ack_p99_samples=" .. tostring(samples)
    print(table.concat(out, " "))
  else
    print("GC stats:", collectgarbage("count"), "KB est.")
  end
end

local function scaled_ops(n)
  n = floor(n * scale + 0.5)
  if n < 1 then n = 1 end
  return n
end

local function skip(name, why)
  if filter and not name:find(filter, 1, true) then return end
  matched = true
  print(string.format("%-22s %2d thr skipped: %s", name, NT, why))
end

local function run(name, perthread_ops, mkworker, setup)
  if filter and not name:find(filter, 1, true) then return end
  matched = true
  perthread_ops = scaled_ops(perthread_ops)
  collectgarbage("collect")
  local shared = setup and setup() or nil
  local gc_before = snapshot_gc_stats()
  local ready = th.channel(NT)
  local start = th.channel(0)
  local ts = {}
  for i = 1, NT do
    ts[i] = assert(th.spawn(function(id, sh, n)
      assert(ready:send(true))
      assert(start:recv())
      return mkworker(id, sh, n)
    end, i, shared, perthread_ops))
  end
  for _ = 1, NT do assert(ready:recv()) end
  -- Include work done by the first worker while later workers are released.
  local t0 = wall()
  for _ = 1, NT do assert(start:send(true)) end
  local sum = 0
  for i = 1, NT do
    local ok, r = ts[i]:join()
    assert(ok, r)
    sum = sum + (r or 0)
  end
  local dt = wall() - t0
  assert(dt > 0, name .. " below timer resolution, increase BENCH_SCALE")
  local total_ops = perthread_ops * NT
  local gc_after = snapshot_gc_stats()
  local p99, samples = poll_ack_p99_delta(gc_before, gc_after)
  print(string.format("%-22s %2d thr %10.3f s  %12.0f ops/s  %12.0f ops/s/thr  (chk %s)  poll_ack_p99_ns=%s samples=%d",
    name, NT, dt, total_ops/dt, total_ops/dt/NT, tostring(sum),
    tostring(p99 or "n/a"), samples))
end

-- 1. Embarrassingly parallel arithmetic: ideal-scaling reference line.
run("arith-MT", 5e7, function(id, _, n)
  local x = 0
  for i = 1, n do x = x + i * 0.5 end
  return x
end)

-- 2. Shared table, read-mostly: gen-header acquire + chain walk scaling.
run("tab_read-shared", 2e7, function(id, sh, n)
  local t = sh.t
  local keys = sh.keys
  local s = 0
  for i = 1, n do s = s + t[keys[i % 4096 + 1]] end
  return s
end, function()
  local t = {}
  local keys = {}
  for i = 1, 4096 do
    local k = "k" .. i
    keys[i] = k
    t[k] = i
  end
  return { t = t, keys = keys }
end)

-- 2b. Historical mixed case: key construction/interning plus shared read.
run("tab_read-keybuild", 2e7, function(id, t, n)
  local s = 0
  for i = 1, n do s = s + t["k" .. (i % 4096 + 1)] end
  return s
end, function()
  local t = {}
  for i = 1, 4096 do t["k" .. i] = i end
  return t
end)

-- 3. Shared table, write-heavy: CAS contention + cooperative resize.
run("tab_write-shared", 2e6, function(id, t, n)
  for i = 1, n do t["k" .. ((i*NT+id) % 8192)] = i end
  return 0
end, function() return {} end)

-- 4. Sharded tables: per-thread table, the upper bound for table writes.
run("tab_write-sharded", 2e6, function(id, _, n)
  local t = {}
  for i = 1, n do t["k" .. (i % 8192)] = i end
  return 0
end)

-- 5. Allocator scalability: per-thread arenas.
run("alloc-MT", 5e6, function(id, _, n)
  local s = 0
  for i = 1, n do
    local t = { i, i+1, i+2 }
    s = s + t[1]
  end
  return s
end)

-- 6. String interning storm: the worst-case shared structure.
run("intern-MT", 1e6, function(id, _, n)
  local s = 0
  local keep = {}
  for i = 1, n do
    local str = "prefix_" .. (i % 65536)
    keep[i % 256 + 1] = str
    s = s + #str
  end
  return s + #(keep[n % 256 + 1] or "")
end)

-- 7. Shared upvalue cell hammering: cell CAS/store visibility cost.
run("cell-shared", 5e6, function(id, sh, n)
  for i = 1, n do sh.inc() end
  return 0
end, function()
  local counter = 0
  return { inc = function() counter = counter + 1 end,
           get = function() return counter end }
end)

-- 8. Channel ping-pong: synchronization latency (pairs of threads).
if NT >= 2 and NT % 2 == 0 then
  run("chan_pingpong", 2e5, function(id, sh, n)
    local a, b = sh[1], sh[2]
    if id % 2 == 1 then
      for i = 1, n do a:send(i); b:recv() end
    else
      for i = 1, n do a:recv(); b:send(i) end
    end
    return 0
  end, function() return { th.channel(0), th.channel(0) } end)
else
  skip("chan_pingpong", "requires an even thread count >= 2")
end

-- 9. Channel throughput: MPMC ring under load.
if NT >= 2 and NT % 2 == 0 then
  run("chan_throughput", 1e6, function(id, ch, n)
    if id % 2 == 1 then
      for i = 1, n do ch:send(i) end
    else
      local s = 0
      for i = 1, n do s = s + (ch:recv() or 0) end
      return s
    end
    return 0
  end, function() return th.channel(1024) end)
else
  skip("chan_throughput", "requires an even thread count >= 2")
end

-- 10. GC pressure under parallel churn: cycles must overlap mutators.
run("gc_churn-MT", 2e6, function(id, _, n)
  local keep = {}
  for i = 1, n do
    keep[i % 1000 + 1] = { tostring(i), { i, i } }
  end
  return #keep
end)

assert(matched, "no matching benchmarks for " .. tostring(filter))
print(("-"):rep(72))
print_gc_stats()
