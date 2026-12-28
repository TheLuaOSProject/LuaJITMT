local buffer = require("string.buffer")
local buf = buffer.new()
local function check(f, expected)
  buf:reset()
  local ok, original = pcall(f)
  assert(not ok and type(original) == "string" and original:find(expected, 1, true))
  local result, calls = {}, 0
  ok, original = xpcall(f, function(err)
    calls = calls + 1
    assert(type(err) == "string" and err:find(expected, 1, true))
    collectgarbage()
    assert(buf:reset():encode({37}):decode()[1] == 37)
    return result
  end)
  assert(not ok and original == result and calls == 1)
end

local function unsupported() end
check(function() return buffer.encode({unsupported}) end, "cannot serialize")
check(function() return buffer.decode("") end, "unexpected end of buffer")
check(function() return buf:encode({unsupported}) end, "cannot serialize")
check(function() return buf:decode() end, "unexpected end of buffer")
check(function() return buffer.new({dict = {"valid", true}}) end, "bad options table")
check(function() return buffer.new({metatable = {{}, true}}) end, "bad options table")
print("t-buffer-serial-errors OK")
