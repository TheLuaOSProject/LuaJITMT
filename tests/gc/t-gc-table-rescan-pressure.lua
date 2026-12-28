local th = require("threading")
local rounds = 5
local n = 10000
local keep = {}

collectgarbage("collect")
local before = th.gcstats()
for r = 1, rounds do
  local t = {}
  local prefix = "table_rescan_pressure_" .. r .. "_"
  for i = 1, n do t[i] = prefix .. i end
  keep[r] = t
end

local mid = th.gcstats()
collectgarbage("collect")
local after = th.gcstats()
assert(keep[rounds][n] == "table_rescan_pressure_" .. rounds .. "_" .. n)
local build_ssb = mid.worker_ssb_converted - before.worker_ssb_converted
local total_ssb = after.worker_ssb_converted - before.worker_ssb_converted
local total_grey = after.worker_grey_drained - before.worker_grey_drained
assert(total_ssb < 4096, "table stores flooded SSB: " .. total_ssb)
assert(total_grey < 4096, "table stores flooded grey rescans: " .. total_grey)
print("table_rescan_build_ssb=" .. build_ssb ..
      " total_ssb=" .. total_ssb .. " total_grey=" .. total_grey)
