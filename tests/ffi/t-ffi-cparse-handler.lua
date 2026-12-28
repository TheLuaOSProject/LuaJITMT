local ffi = require("ffi")
ffi.cdef("typedef int lj_handler_arg;")

local function check(f)
  local ok, original = pcall(f)
  assert(not ok and type(original) == "string")
  local result, calls = {}, 0
  local handled, err = xpcall(f, function(message)
    calls = calls + 1
    assert(message == original)
    collectgarbage()
    ffi.cdef("/* empty declaration list */")
    assert(ffi.sizeof(ffi.typeof("lj_handler_arg (*)(double)")) == ffi.sizeof("void *"))
    local nested, reason = pcall(ffi.typeof, "missing_nested_handler_type")
    assert(not nested and type(reason) == "string")
    return result
  end)
  assert(not handled and err == result and calls == 1)
end

check(function() ffi.cdef("typedef struct { int x; } lj_handler_aborted; bad ?") end)
check(function() ffi.typeof("no_such_handler_type ?") end)
assert(not pcall(ffi.typeof, "lj_handler_aborted"))
assert(ffi.sizeof("lj_handler_arg") == ffi.sizeof("int"))
print("t-ffi-cparse-handler OK")
