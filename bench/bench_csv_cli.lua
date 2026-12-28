local csv = require("bench_csv")
local driver = require("bench_driver")
local read_file = require("suite_utils").read_file

local function usage()
  io.stderr:write([[
usage:
  bench_csv_cli.lua baseline-csv <jit.txt> <interp.txt>
  bench_csv_cli.lua ns-csv <bench.txt> <column>
  bench_csv_cli.lua compare-csv <baseline.csv> <current.csv>
  bench_csv_cli.lua compare-bench-text <baseline.txt> <current.txt>
  bench_csv_cli.lua run-baseline <bin> <bench.lua> <out.csv>
  bench_csv_cli.lua split-baseline <bin> <bench.lua> <jit.csv> <interp.csv>
  bench_csv_cli.lua compare <old-bin> <new-bin> <bench.lua>
  bench_csv_cli.lua scaling <bin> <bench_mt.lua>
  bench_csv_cli.lua run <bench-dir> <mode> [args...]
]])
  os.exit(2)
end

local function write_compare(result)
  if result.ok then
    io.write(csv.format_compare(result))
    return
  end
  io.stderr:write(csv.format_compare(result))
  for _, err in ipairs(result.errors) do
    if err:match("^missing column") then os.exit(2) end
  end
  os.exit(1)
end

-- Resolve the shell driver's defaults here so direct CLI runs and the
-- three shell modes use the same validation and output paths.
local function resolve_run(dir, mode, first, second, extra)
  if not first or extra then usage() end
  dir = dir:gsub("/$", "") .. "/"
  if mode == "compare" and second then
    return { "compare", first, second, dir .. "bench.lua" }
  elseif mode == "scaling" and not second then
    return { "scaling", first, dir .. "bench_mt.lua" }
  elseif mode == "baseline" and not second then
    local host = driver.command_output({ "hostname" }):gsub("%s+$", "")
    host = host:gsub("[^%w_.-]", "_")
    return { "split-baseline", first, dir .. "bench.lua",
             dir .. "baseline_jit_" .. host .. ".csv",
             dir .. "baseline_interp_" .. host .. ".csv" }
  end
  usage()
end

local function main(args)
  -- Keep the old CLI spellings usable by scripts outside the tree.
  local aliases = { ["aux-run"] = "run", ["aux-baseline"] = "split-baseline",
                    ["aux-compare"] = "compare", ["aux-scaling"] = "scaling" }
  local cmd = aliases[args[1]] or args[1]
  if cmd == "run" then
    args = resolve_run(args[2], args[3], args[4], args[5], args[6])
    cmd = args[1]
  end
  local opts = {
    filter = os.getenv("BENCH_FILTER"),
    threads = os.getenv("BENCH_THREADS"),
    column = os.getenv("BENCH_COLUMN") or "jit_ns_per_op",
    max = os.getenv("BENCH_GEOMEAN_MAX")
  }
  local a, b, c, d = args[2], args[3], args[4], args[5]
  if cmd == "baseline-csv" and #args == 3 then
    io.write(csv.baseline_csv_from_text(read_file(a), read_file(b)))
  elseif cmd == "ns-csv" and #args == 3 then
    io.write(csv.ns_csv_from_text(read_file(a), b))
  elseif cmd == "compare-csv" and #args == 3 then
    write_compare(csv.compare(read_file(a), read_file(b), opts))
  elseif cmd == "compare-bench-text" and #args == 3 then
    write_compare(csv.compare_bench_text(read_file(a), read_file(b), opts))
  elseif cmd == "run-baseline" and #args == 4 then
    driver.write_baseline_csv(a, b, c, opts)
    io.write("wrote ", c, "\n")
  elseif cmd == "split-baseline" and #args == 5 then
    driver.write_split_baselines(a, b, c, d, opts)
    io.write("wrote baseline CSVs\n")
  elseif cmd == "compare" and #args == 4 then
    write_compare(driver.compare_bins(a, b, c, opts))
  elseif cmd == "scaling" and #args == 3 then
    driver.run_scaling(a, b, opts)
  else
    usage()
  end
end

local ok, err = pcall(main, arg)
if not ok then
  io.stderr:write(tostring(err), "\n")
  os.exit(1)
end
