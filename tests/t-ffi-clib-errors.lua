local ffi = require("ffi")
ffi.cdef[[
int abs(int);
extern int lj_mt_missing_library_variable;
]]

local function read(lib, name)
  return lib[name]
end

local function write(lib, name)
  lib[name] = 31
end

for _, lib in ipairs({ffi.C, ffi.load("c")}) do
  for _, name in ipairs({"lj_mt_missing_library_variable",
                         "lj_mt_undeclared_library_name"}) do
    for _, access in ipairs({read, write}) do
      local function lookup() return access(lib, name) end
      local ok, err = pcall(lookup)
      assert(not ok and type(err) == "string" and err:find(name, 1, true))
      local calls, result = 0, {}
      ok, err = xpcall(lookup, function(message)
        calls = calls + 1
        assert(type(message) == "string" and message:find(name, 1, true))
        collectgarbage()
        assert(lib.abs(-19) == 19)
        return result
      end)
      assert(not ok and calls == 1 and err == result)
    end
  end
end
print("t-ffi-clib-errors OK")
