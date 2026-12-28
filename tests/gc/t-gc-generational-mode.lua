local threading = require"threading"

local function stats_mode()
  local stats = threading.gcstats()
  assert(type(stats) == "table")
  assert(type(stats.generational) == "number")
  assert(type(stats.cycle_minor_requested) == "number")
  assert(type(stats.cycle_sweep_minor) == "number")
  assert(type(stats.minor_sweep_enabled) == "number")
  assert(type(stats.cycle_roots_minor) == "number")
  assert(type(stats.minor_roots_enabled) == "number")
  assert(type(stats.major_cycle_starts) == "number")
  assert(type(stats.minor_cycle_requests) == "number")
  assert(type(stats.minor_cycle_starts) == "number")
  assert(type(stats.minor_sweep_deferred) == "number")
  assert(type(stats.minor_sweep_arenas) == "number")
  assert(type(stats.minor_roots_deferred) == "number")
  assert(type(stats.major_root_scans) == "number")
  assert(type(stats.minor_root_scans) == "number")
  assert(type(stats.minor_survival_base_live) == "number")
  assert(type(stats.minor_survival_bytes) == "number")
  assert(type(stats.minor_survival_pct) == "number")
  assert(type(stats.minor_survival_threshold_pct) == "number")
  assert(type(stats.minor_survival_major_requests) == "number")
  assert(type(stats.cycle_alloc_bytes) == "number")
  assert(type(stats.remembered_barriers) == "number")
  assert(type(stats.remembered_pushed) == "number")
  assert(type(stats.remembered_overflows) == "number")
  assert(type(stats.remembered_filtered) == "number")
  assert(type(stats.remembered_drained) == "number")
  return stats.generational, stats
end

local prev = threading.gcmode("incremental")
assert(prev == "incremental" or prev == "generational")
assert(stats_mode() == 0)

assert(threading.gcmode("generational") == "incremental")
assert(stats_mode() == 1)

assert(threading.gcmode("generational") == "generational")
assert(stats_mode() == 1)

local _, before_collect = stats_mode()
assert(before_collect.minor_sweep_enabled == 0)
assert(before_collect.minor_roots_enabled == 0)
collectgarbage("collect")
local _, after_collect = stats_mode()
assert(after_collect.cycle_minor_requested == 0)
assert(after_collect.cycle_sweep_minor == 0)
assert(after_collect.cycle_roots_minor == 0)
-- b1.2 keeps remembered publication active but deliberately falls every
-- generational request back to a full major until the non-table IDLE mutation
-- audit is complete. Physical minor sweep/root elision is b1.2.1 work.
assert(after_collect.minor_sweep_enabled == 0)
assert(after_collect.minor_roots_enabled == 0)
assert(after_collect.minor_survival_threshold_pct == 80)
assert(after_collect.minor_survival_pct >= 0)
assert(after_collect.minor_survival_pct <= 100)
assert(after_collect.major_cycle_starts >= before_collect.major_cycle_starts)
assert(after_collect.minor_cycle_requests == before_collect.minor_cycle_requests)
assert(after_collect.minor_cycle_starts == before_collect.minor_cycle_starts)

-- A loader pushes the embedded empty string as its error accumulator.
-- Remembering this immortal leaf must never veto subsequent collection.
collectgarbage("stop")
package.preload.gen_empty = function() return true end
assert(require("gen_empty"))
collectgarbage("collect")
local _, after_empty = stats_mode()
assert(after_empty.major_cycle_starts > after_collect.major_cycle_starts)

-- Capturing two tables constructs two private upvalues before either
-- becomes visible. Only their payloads can enter the remembered set here.
local function capture(a, b)
  return function() return a[1] + b[1] end
end
local get = capture({19}, {23})
collectgarbage("collect")
local _, after_capture = stats_mode()
assert(after_capture.major_cycle_starts > after_empty.major_cycle_starts)
assert(get() == 42)
collectgarbage("restart")

local _, before_remember = stats_mode()
local holder = {}
local fallback_seen = false
for i = 1, 65536 do
  holder[i] = {i}
  if i % 256 == 0 then
    collectgarbage("step", 1)
    local _, sample = stats_mode()
    if sample.major_cycle_starts > before_remember.major_cycle_starts then
      fallback_seen = true
      break
    end
  end
end
local _, after_remember = stats_mode()
assert(fallback_seen)
assert(after_remember.remembered_barriers > before_remember.remembered_barriers)
assert(after_remember.remembered_pushed > before_remember.remembered_pushed)
assert(after_remember.remembered_overflows >= before_remember.remembered_overflows)
assert(after_remember.remembered_filtered >= before_remember.remembered_filtered)
assert(after_remember.remembered_drained >= before_remember.remembered_drained)
assert(after_remember.minor_cycle_requests >= before_remember.minor_cycle_requests)
assert(after_remember.minor_cycle_starts == before_remember.minor_cycle_starts)
assert(after_remember.major_cycle_starts > before_remember.major_cycle_starts)
assert(after_remember.minor_sweep_deferred >= before_remember.minor_sweep_deferred)
assert(after_remember.minor_sweep_arenas >= before_remember.minor_sweep_arenas)
assert(after_remember.minor_roots_deferred >= before_remember.minor_roots_deferred)

local victim = {}
local weak = setmetatable({victim}, {__mode = "v"})
collectgarbage("collect")
collectgarbage("stop")
local keep = assert(loadstring("return function() return 'parser child' end"))()
victim = nil
collectgarbage("collect")
assert(weak[1] == nil and keep() == "parser child")
collectgarbage("restart")

assert(threading.gcmode("incremental") == "generational")
assert(stats_mode() == 0)
local _, after_incremental = stats_mode()
assert(after_incremental.minor_sweep_enabled == 0)
assert(after_incremental.minor_roots_enabled == 0)
assert(after_incremental.minor_survival_pct == 0)
assert(after_incremental.minor_survival_bytes == 0)

assert(threading.gcmode("incremental") == "incremental")
assert(stats_mode() == 0)

print("t-gc-generational-mode OK")
