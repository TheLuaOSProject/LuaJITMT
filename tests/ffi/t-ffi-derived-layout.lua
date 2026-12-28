local ffi = require("ffi")
ffi.cdef[[
struct lj_layout_incomplete;
typedef int &lj_layout_ref;
typedef int lj_layout_function(double);
typedef int lj_layout_variable[?];
typedef int lj_layout_items[3];
typedef int lj_layout_aligned __attribute__((aligned(16)));
typedef struct { int x; } lj_layout_point;
]]

for _, t in ipairs({
  "void[2]", "const void[0]", "struct lj_layout_incomplete[2][3]",
  "lj_layout_function[2]", "lj_layout_variable[3]", "lj_layout_ref[2]",
  "lj_layout_ref *", "lj_layout_ref * const *", "lj_layout_ref *[2]",
  "double[268435456]", "double[0][268435456]",
}) do
  for _, query in ipairs({ffi.typeof, ffi.sizeof, ffi.alignof}) do
    local ok, err = pcall(query, t)
    assert(not ok and type(err) == "string", t)
  end
end

local ptrsize = ffi.sizeof("void *")
assert(ffi.alignof("struct lj_layout_incomplete *[3]") == ptrsize)
assert(ffi.alignof("lj_layout_function *") == ptrsize)
assert(ffi.sizeof("lj_layout_point[3][2]") == 6 * ffi.sizeof("int"))
assert(ffi.alignof("lj_layout_point[0]") == ffi.alignof("int"))
assert(ffi.alignof("const lj_layout_aligned") == 16)
local row = ffi.new("const lj_layout_items", {21, 22, 23})
assert(row[0] == 21 and not pcall(function() row[0] = 1 end))
assert(tostring(ffi.typeof("volatile lj_layout_variable")) ==
       tostring(ffi.typeof("volatile int[?]")))
assert(tostring(ffi.typeof("const lj_layout_function *")) ==
       tostring(ffi.typeof("int (*const)(double)")))

ffi.cdef[[
typedef int lj_layout_binary(int left, int right);
typedef lj_layout_binary *lj_layout_binary_ptr;
typedef lj_layout_binary lj_layout_binary_alias;
typedef int lj_layout_vararg(const char *format, ...);
typedef lj_layout_vararg *lj_layout_vararg_ptr;
]]
local function signature(ct)
  return ffi.typeinfo(tonumber(ct))
end
local function pointee(ct)
  return ffi.typeinfo(bit.band(signature(ct).info, 0xffff))
end
for _, name in ipairs({"lj_layout_binary", "const lj_layout_binary_alias",
                       "lj_layout_vararg"}) do
  local a, b = ffi.typeof(name), ffi.typeof(name)
  assert(a ~= b and not ffi.istype(a, b) and not ffi.istype(name, a))
  local p, q = ffi.typeof(name.." *"), ffi.typeof(name.." *")
  assert(p ~= q and ffi.istype(p, q))
  local f, g = signature(a), pointee(p)
  local is_vararg = name == "lj_layout_vararg"
  local declared = pointee(ffi.typeof(is_vararg and "lj_layout_vararg_ptr" or
                                                     "lj_layout_binary_ptr"))
  assert(f.info == declared.info and f.sib == declared.sib and f.sib)
  assert(f.info == g.info and f.size == g.size and f.sib == g.sib)
  assert(f.size == (is_vararg and 1 or 2))
end
local ptr = ffi.typeof("lj_layout_binary_ptr")
assert(ptr == ffi.typeof("lj_layout_binary_ptr"))
assert(ffi.typeof("const lj_layout_binary_ptr") == ffi.typeof("lj_layout_binary_ptr const"))
assert(tostring(ffi.typeof("const lj_layout_binary * volatile *")) ==
       tostring(ffi.typeof("int (*const volatile *)(int, int)")))
local array = ffi.typeof("lj_layout_binary *[2]")
assert(array ~= ffi.typeof("lj_layout_binary *[2]") and ffi.sizeof(array) == 2 * ptrsize)

local cb = ffi.cast(ptr, function(a, b) return a - b end)
local casts = {}
for i = 1, 120 do  -- Allow the cast to record before inspecting its result.
  casts[i] = ffi.cast("lj_layout_binary *", cb)
end
local previous
for _, cast in ipairs(casts) do
  local current = ffi.typeof(cast)
  assert(previous ~= current and ffi.istype(ptr, cast) and cast(45, 3) == 42)
  previous = current
end
cb:free()

local before = tonumber(ffi.typeof("lj_layout_binary"))
for _, name in ipairs({"lj_layout_binary[2]", "lj_layout_binary *[2][536870912]"}) do
  assert(not pcall(ffi.typeof, name))
end
assert(tonumber(ffi.typeof("lj_layout_binary")) == before + 1)
print("t-ffi-derived-layout OK")
