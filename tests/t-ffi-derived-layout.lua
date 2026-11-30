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
print("t-ffi-derived-layout OK")
