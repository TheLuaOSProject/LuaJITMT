local bench_csv = require("bench_csv")
local utils = require("suite_utils")

local M = {}

local shell_quote = utils.shell_quote

local function status_ok(ok, why, code)
  if type(ok) == "number" then return ok == 0, ok end
  return ok == true and (code == nil or code == 0), code or why or ok
end

local function add_env(parts, env)
  if not env then return end
  local names = {}
  for name in pairs(env) do
    if not tostring(name):match("^[A-Za-z_][A-Za-z0-9_]*$") then
      error("invalid environment variable name: " .. tostring(name), 3)
    end
    names[#names + 1] = name
  end
  table.sort(names)
  for i = 1, #names do
    local name = names[i]
    parts[#parts + 1] = name .. "=" .. shell_quote(env[name])
  end
end

local function argv_command(argv, opts)
  opts = opts or {}
  local parts = {}
  add_env(parts, opts.env)
  if opts.timeout then
    parts[#parts + 1] = utils.timeout_prefix(opts.timeout)
  end
  for i = 1, #argv do
    parts[#parts + 1] = shell_quote(argv[i])
  end
  local cmd = table.concat(parts, " ")
  if opts.stderr then cmd = cmd .. " 2>&1" end
  return cmd
end

function M.command_output(argv, opts)
  local cmd = argv_command(argv, opts)
  return utils.capture_command(cmd)
end

function M.assert_file(path, what)
  local f = io.open(path, "rb")
  if f then f:close(); return end
  error((what or "file") .. " not found: " .. tostring(path), 2)
end

function M.assert_executable(path, what)
  local ok, why, code = os.execute("test -x " .. shell_quote(path))
  local success = status_ok(ok, why, code)
  if not success then
    error((what or "executable") .. " is not executable: " .. tostring(path), 2)
  end
end

function M.bench_text(bin, bench_lua, jitflag, opts)
  opts = opts or {}
  local argv = { bin }
  if jitflag and jitflag ~= "" then argv[#argv + 1] = jitflag end
  argv[#argv + 1] = bench_lua
  if opts.filter and opts.filter ~= "" then argv[#argv + 1] = opts.filter end
  return M.command_output(argv, {
    timeout = opts.timeout,
    stderr = opts.stderr,
    env = opts.env
  })
end

function M.best_bench_text(bin, bench_lua, jitflag, opts)
  opts = opts or {}
  local n = tonumber(opts.samples or 1)
  assert(n and n >= 1 and n < math.huge and n == math.floor(n),
         "expected a positive integer sample count")
  local first = M.bench_text(bin, bench_lua, jitflag, opts)
  if n == 1 then return first end
  local best = bench_csv.parse_bench_text(first)
  for sample = 2, n do
    local next_run = M.bench_text(bin, bench_lua, jitflag, opts)
    local parsed = bench_csv.parse_bench_text(next_run)
    bench_csv.check_same_cases(best, parsed, "sample " .. sample)
    for _, row in ipairs(parsed.rows) do
      local cur = best.by_name[row.name]
      if row.ns_per_op < cur.ns_per_op then
        cur.total_s, cur.ns_per_op = row.total_s, row.ns_per_op
      end
    end
  end
  local out = {}
  for _, row in ipairs(best.rows) do
    out[#out + 1] = ("%s %.6f %.6f"):format(row.name, row.total_s, row.ns_per_op)
  end
  return table.concat(out, "\n") .. "\n"
end

local function run_modes(bin, bench_lua, opts)
  M.assert_executable(bin, "benchmark LuaJIT binary")
  M.assert_file(bench_lua, "benchmark harness")
  local jit_text = M.bench_text(bin, bench_lua, "-jon", opts)
  local interp_text = M.bench_text(bin, bench_lua, "-joff", opts)
  return jit_text, interp_text
end

function M.write_baseline_csv(bin, bench_lua, out, opts)
  local data = bench_csv.baseline_csv_from_text(run_modes(bin, bench_lua, opts))
  utils.write_file(out, data)
end

function M.write_split_baselines(bin, bench_lua, jit_out, interp_out, opts)
  local jit, interp = bench_csv.split_baseline_csv(run_modes(bin, bench_lua, opts))
  utils.write_file(jit_out, jit)
  utils.write_file(interp_out, interp)
end

function M.compare_bins(old_bin, new_bin, bench_lua, opts)
  opts = opts or {}
  M.assert_executable(old_bin, "old benchmark LuaJIT binary")
  M.assert_executable(new_bin, "new benchmark LuaJIT binary")
  M.assert_file(bench_lua, "benchmark harness")
  local column = opts.column or "jit_ns_per_op"
  assert(column == "jit_ns_per_op" or column == "interp_ns_per_op",
         "unknown benchmark column " .. column)
  local mode = column == "interp_ns_per_op" and "-joff" or "-jon"
  return bench_csv.compare_bench_text(
    M.best_bench_text(old_bin, bench_lua, mode, opts),
    M.best_bench_text(new_bin, bench_lua, mode, opts),
    opts)
end

local function split_words(s)
  local out = {}
  for w in tostring(s or ""):gmatch("%S+") do out[#out + 1] = w end
  return out
end

function M.run_scaling(bin, bench_mt_lua, opts)
  opts = opts or {}
  M.assert_executable(bin, "scaling LuaJIT binary")
  M.assert_file(bench_mt_lua, "MT benchmark harness")
  local threads = split_words(opts.threads or "1 2 4 8")
  if #threads == 0 then error("empty BENCH_THREADS", 2) end
  for i = 1, #threads do
    local argv = { bin, bench_mt_lua, threads[i] }
    if opts.filter and opts.filter ~= "" then argv[#argv + 1] = opts.filter end
    io.write("== ", threads[i], " threads ==\n")
    io.write(M.command_output(argv, { timeout = opts.timeout, stderr = true }))
  end
end

M.shell_quote = shell_quote

return M
