-- Run from tests/stock/test with LUAJIT_STOCK pointing to a v2 compiler.
-- Keep the producer alive across generated test cases. Length prefixes let
-- both source and chunk names include newlines, and dumps include NULs.
local header = "\27LJ\2"

local function compile(strip)
  for lengths in io.lines() do
    local n, m = lengths:match("^(%d+) (%d+)$")
    local source = n == "0" and "" or assert(io.read(tonumber(n)))
    local name = m == "0" and "" or assert(io.read(tonumber(m)))
    local fn, err = loadstring(source, name)
    local output = fn and string.dump(fn, strip) or err
    io.write(fn and "ok " or "error ", #output, "\n", output)
    io.flush()
  end
end

if arg[1] == "--compile" then
  return compile(arg[2] == "--strip")
end

local function quote(value)
  return "'" .. value:gsub("'", "'\\''") .. "'"
end

-- io.popen supplies stdout. Give the compiler a private input FIFO and
-- unlink it once both ends are open, before the test runner can call os.exit.
local function start_compiler()
  local stock = os.getenv("LUAJIT_STOCK") or "luajit"
  local tmp = os.getenv("TMPDIR") or "/tmp"
  local mktemp = assert(io.popen("mktemp -d " .. quote(tmp .. "/lj-stock.XXXXXXXX")))
  local dir = mktemp:read("*l")
  mktemp:close()
  assert(dir and dir ~= "", "cannot create stock compiler directory")
  local fifo = dir .. "/source"
  local command = quote(stock) .. " " .. quote(arg[0]) .. " --compile"
  if os.getenv("BCCELL_STRIP") == "1" then command = command .. " --strip" end
  if os.execute("mkfifo " .. quote(fifo)) ~= 0 then
    os.remove(dir)
    error("cannot create stock compiler FIFO")
  end
  local response, err = io.popen(command .. " <" .. quote(fifo))
  if not response then
    os.remove(fifo)
    os.remove(dir)
    error(err)
  end
  local request = assert(io.open(fifo, "w"))
  assert(os.remove(fifo))
  assert(os.remove(dir))
  return request, response
end

local request, response = start_compiler()
local function translate(source, name)
  name = name or "=(stock-v2)"
  assert(request:write(#source, " ", #name, "\n", source, name))
  assert(request:flush())
  local line = assert(response:read("*l"), "stock compiler ended unexpectedly")
  local status, size = line:match("^(%a+) (%d+)$")
  assert(status == "ok" or status == "error", "bad stock compiler response")
  local output = assert(response:read(tonumber(size)))
  assert(#output == tonumber(size), "truncated stock compiler response")
  if status == "error" then return nil, output end
  assert(output:sub(1, 4) == header, "LUAJIT_STOCK must produce v2 bytecode")
  return output
end

local original_load, original_loadstring = load, loadstring
function loadstring(source, name)
  if type(source) ~= "string" or source:byte(1) == 27 then
    return original_loadstring(source, name)
  end
  local dump, err = translate(source, name)
  if not dump then return nil, err end
  return original_loadstring(dump, name)
end

function load(reader, name, mode, env)
  local source = reader
  if type(reader) == "function" then
    local chunks = {}
    while true do
      local piece = reader()
      if piece == nil or piece == "" then break end
      chunks[#chunks + 1] = piece
    end
    source = table.concat(chunks)
  end
  if type(source) ~= "string" or source:byte(1) == 27 or
     (mode and (type(mode) ~= "string" or not mode:find("t", 1, true))) then
    return original_load(source, name, mode, env)
  end
  local dump, err = translate(source, name)
  if not dump then return nil, err end
  return original_load(dump, name, "b", env)
end

if os.getenv("BCCELL_NOJIT") and jit then
  jit.off()
  jit = nil
end
-- Activate shared-heap execution, then restore the stock library surface.
assert(require("threading").spawn(function() return true end):join())
threading = nil
package.loaded.threading = nil
local suite = assert(loadfile("test.lua"))
if #arg == 0 then
  suite("--quiet")
else
  suite(unpack(arg))
end
request:close()
response:close()
