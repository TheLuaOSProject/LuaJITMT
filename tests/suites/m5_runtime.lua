local runtime = require("suite_runtime")
local build = require("suite_build")

local build_and_run_luajit_code = runtime.build_and_run_luajit_code
local build_and_run_luajit_script = runtime.build_and_run_luajit_script
local build_and_run_c = build.build_and_run_c
local luajit_script = runtime.luajit_script

local function ctype_name_smoke()
  return [=[
local ffi = require"ffi"
for i = 1, 40 do
  ffi.cdef(([[typedef struct { int a; double b; } lj_ctype_name_s_%d;
typedef enum { LJ_CTYPE_NAME_E_%d = %d } lj_ctype_name_e_%d;]]):format(i, i, i, i))
  local ct = ffi.typeof(("lj_ctype_name_s_%d"):format(i))
  local x = ct(i, i + 0.5)
  assert(x.a == i and x.b == i + 0.5)
  local et = ffi.typeof(("lj_ctype_name_e_%d"):format(i))
  assert(tonumber(et(i)) == i)
  collectgarbage("collect")
end
local mt = ffi.metatype("struct { int x; }", {
  __index = { value = function(self) return self.x end }
})
assert(mt(7):value() == 7)
print("ctype-name-publish-smoke OK")
]=]
end

local function jit_hash_store_smoke()
  return [[
local trace_count = require("jit_harness").trace_count

jit.flush()
jit.opt.start("hotloop=1", "hotexit=1")
local h = { stable = 0 }
for i = 1, 200 do
  h.stable = i
end
assert(h.stable == 200)
assert(trace_count(200) > 0, "existing hash table store did not trace")

jit.flush()
jit.opt.start("hotloop=1", "hotexit=1")
local a = { 0 }
for i = 1, 200 do
  a[1] = i
end
assert(a[1] == 200)
assert(trace_count(200) > 0, "existing array table store did not trace")

jit.flush()
jit.opt.start("hotloop=1", "hotexit=1")
local hn = {}
for i = 1, 200 do
  hn["k" .. i] = i
end
assert(hn.k200 == 200)
assert(trace_count(200) > 0, "new string hash table store did not trace")

jit.flush()
jit.opt.start("hotloop=1", "hotexit=1")
local function array_insert(n)
  local out = { 0 }
  for i = 1, n do
    local an = {}
    an[1] = i
    out = an
  end
  return out
end
local an = array_insert(80)
assert(an[1] == 80)
assert(trace_count(200) > 0, "fresh array slot table store did not trace")
]]
end

local function jit_table_fload_mutable_smoke()
  return [[
jit.opt.start("hotloop=1")
local sum = 0
local t = {}
for i = 1, 80 do t[i] = i end
for r = 1, 200 do
  if r == 75 then
    for i = 81, 180 do t[i] = i end
  end
  sum = sum + (t[(r % 180) + 1] or 0)
end
assert(sum > 0)
]]
end

local function jit_href_node_order_smoke()
  return [[
jit.opt.start("hotloop=1")
local t, keys = {}, {}
for i = 1, 128 do
  local k = "dyn" .. i
  keys[i] = k
  t[k] = i
end
local sum = 0
for i = 1, 800 do
  local k = keys[(i % 128) + 1]
  sum = sum + (t[k] or 0)
end
assert(sum > 0)
]]
end

local function jit_hrefk_record_snapshot_smoke()
  return [[
jit.opt.start("hotloop=1")
local t = { stable_key = 17, other = 23 }
local sum = 0
for i = 1, 800 do
  sum = sum + t.stable_key
end
assert(sum == 800 * 17)
]]
end

local function udtype_publish_smoke()
  return [[
local ffi = require"ffi"
ffi.cdef"int puts(const char *);"
assert(type(ffi.C.puts) == "cdata")

local f = io.tmpfile()
assert(io.type(f) == "file")
f:close()
assert(io.type(f) == "closed file")

local ok, buffer = pcall(require, "string.buffer")
if ok then
  for i = 1, 32 do
    local b = buffer.new(i % 8)
    collectgarbage("collect")
    assert(type(b) == "userdata")
  end
end

local th = require"threading"
local m = th.mutex()
assert(m:trylock() == true)
assert(m:trylock() == false)
assert(m:unlock() == nil)
local ch = th.channel(2)
assert(ch:send("x") == true)
local v, okrecv = ch:recv()
assert(v == "x" and okrecv == true)
local me = th.current()
assert(type(me:id()) == "number")
collectgarbage("collect")
collectgarbage("collect")
print("udtype-publish-smoke OK")
]]
end

return function(add)
  add({
    name = "m5_buffer_publish",
    description = "string.buffer publication thread smoke",
    run = function(t)
      t:build({ quiet = true })
      luajit_script(t, "library/t-buffer-serial-errors.lua", nil, { jon = true })
      luajit_script(t, "library/t-buffer-serial-errors.lua", nil, { joff = true })
      luajit_script(t, "library/t-buffer-thread-safety.lua", nil, { joff = true })
      luajit_script(t, "library/t-buffer-thread-safety.lua", nil, { jon = true })
      luajit_script(t, "library/t-buffer-concurrent-public.lua", nil, { joff = true })
      luajit_script(t, "library/t-buffer-concurrent-public.lua", nil, { jon = true })
      if jit.os == "Linux" then
        build_and_run_c(t, t:tmp("lj_t-buffer-consume"), "library/t-buffer-consume.c", {
          build = false, timeout = "35s",
          libs = { "-lm", "-ldl", "-pthread", "-Wl,--wrap=lj_str_new" }
        })
      end
      print("M5 string.buffer publication smoke passed")
    end
  })

  add({
    name = "m5_buffer_progress",
    description = "buffer operations with a suspended writer or metadata collector",
    run = function(t)
      if jit.os ~= "Linux" then return end
      local flags = build.assert_flag ..
                    " -DLJ_BUF_TEST_HELPERS -DLJ_GC2_TEST_HELPERS"
      build.with_default_build_restore(t, function()
        t:build({ clean = true, quiet = true, xcflags = flags })
        build_and_run_c(t, t:tmp("lj_t-buffer-progress"), "library/t-buffer-progress.c", {
          build = false, cflags = flags, timeout = "65s"
        })
      end)
    end
  })

  add({
    name = "m5_ctype_name_publish",
    description = "CType.name publication smoke test",
    run = function(t)
      build_and_run_luajit_code(t, ctype_name_smoke(), {
        clean = false,
        joff = true
      })
      print("M5 CType.name publication smoke passed")
    end
  })

  add({
    name = "m5_jit_hash_store_nyi",
    description = "JIT table-store bridge smoke",
    run = function(t)
      build_and_run_luajit_code(t, jit_hash_store_smoke())
      print("M5 JIT table-store bridge smoke passed")
    end
  })

  add({
    name = "m5_jit_table_fload_mutable",
    description = "JIT table field FLOAD mutability smoke",
    run = function(t)
      build_and_run_luajit_code(t, jit_table_fload_mutable_smoke())
      print("M5 JIT table FLOAD mutability smoke passed")
    end
  })

  add({
    name = "m5_jit_href_node_order",
    description = "x64 JIT HREF table node/hmask load ordering smoke",
    run = function(t)
      build_and_run_luajit_code(t, jit_href_node_order_smoke())
      print("M5 JIT HREF node-header hmask smoke passed")
    end
  })

  add({
    name = "m5_jit_hrefk_record_snapshot",
    description = "JIT HREFK recorder table shape snapshot smoke",
    run = function(t)
      build_and_run_luajit_code(t, jit_hrefk_record_snapshot_smoke())
      print("M5 JIT HREFK recorder snapshot smoke passed")
    end
  })

  add({
    name = "m5_udtype_publish",
    description = "userdata type publication smoke",
    run = function(t)
      build_and_run_luajit_code(t, udtype_publish_smoke(), {
        clean = false,
        joff = true
      })
      print("M5 userdata type publication smoke passed")
    end
  })

  add({
    name = "m5_threading_alloc",
    description = "per-TG allocator routing under spawned Lua threads",
    run = function(t)
      build_and_run_luajit_script(t, "threading/t-threading-alloc.lua",
        { "4", "6000" }, { joff = true, timeout = "20s" })
      print("M5 threading allocator routing tests passed")
    end
  })

  add({
    name = "m5_math_random_tg",
    description = "per-TG math.random regression test",
    run = function(t)
      build_and_run_luajit_script(t, "library/t-math-random-tg.lua", nil,
        { joff = true })
    end
  })

  add({
    name = "m5_prng_seed_native",
    description = "no-argument math.randomseed native entropy behavior",
    run = function(t)
      build_and_run_c(t, t:tmp("lj_t-prng-seed-native"),
                      "library/t-prng-seed-native.c")
      luajit_script(t, "library/t-prng-seed-native.lua", nil, { joff = true })
    end
  })

  add({
    name = "m5_os_reentrant",
    description = "os.date/tmpname reentrancy and setlocale behavior",
    run = function(t)
      build_and_run_c(t, t:tmp("lj_t-os-setlocale-entering"),
                      "library/t-os-setlocale-entering.c")
      if jit.os == "Linux" then
        build.compile_and_run_c(t, t:tmp("lj_t-os-setlocale-result"),
                                "library/t-os-setlocale-result.c", {
          timeout = "20s",
          libs = { "-lm", "-ldl", "-pthread",
                   "-Wl,--wrap=setlocale", "-Wl,--wrap=lua_pushstring" }
        })
        build.compile_and_run_c(t, t:tmp("lj_t-os-setlocale-attach"),
                                "library/t-os-setlocale-attach.c", {
          timeout = "20s",
          libs = { "-lm", "-ldl", "-pthread", "-Wl,--wrap=setlocale",
                   "-Wl,--wrap=lj_locale_wait_attach" }
        })
      end
      build_and_run_luajit_script(t, "library/t-os-reentrant.lua", nil, {
        joff = true,
        env = {
          LJ_M5_OS_THREADS = os.getenv("LJ_M5_OS_THREADS") or "8",
          LJ_M5_OS_ITERS = os.getenv("LJ_M5_OS_ITERS") or "200"
        }
      })
    end
  })

  add({
    name = "m5_libc_error_reentrant",
    description = "reentrant libc error-string formatting behavior",
    run = function(t)
      build_and_run_luajit_script(t, "library/t-libc-error-reentrant.lua", nil, {
        joff = true,
        env = {
          LJ_M5_ERRNO_THREADS = os.getenv("LJ_M5_ERRNO_THREADS") or "6",
          LJ_M5_ERRNO_ITERS = os.getenv("LJ_M5_ERRNO_ITERS") or "160"
        }
      })
    end
  })

  add({
    name = "m5_parser_capture_meta",
    description = "parser captured-local metadata behavior",
    run = function(t)
      build_and_run_luajit_script(t, "bytecode/t-parser-capture-meta.lua", nil,
        { xcflags = build.assert_flag })
    end
  })

  add({
    name = "m5_parser_gc2_roots",
    description = "parser raw-root, proto handoff, and protected unwind behavior",
    run = function(t)
      build_and_run_c(t, t:tmp("lj_t-parser-gc2-roots"),
                      "bytecode/t-parser-gc2-roots.c", { xcflags = build.assert_flag })
      build_and_run_luajit_script(t, "bytecode/t-parser-gc2-roots.lua", nil,
        { xcflags = build.assert_flag, joff = true })
    end
  })

  add({
    name = "m5_function_construction_anchors",
    description = "function construction anchors and exact OOM cancellation",
    run = function(t)
      local flags = build.assert_flag .. " -DLJ_FUNC_TEST_HELPERS"
      build_and_run_c(t, t:tmp("lj_t-func-construction-anchor"),
                      "vm/t-func-construction-anchor.c", {
        clean = true,
        xcflags = flags,
        cflags = flags,
        timeout = "20s"
      })
    end
  })

  add({
    name = "m5_userdata_construction_roots",
    description = "READY-safe userdata construction and error-root cleanup",
    run = function(t)
      local flags = build.assert_flag .. " -DLJ_UDATA_TEST_HELPERS"
      build.with_default_build_restore(t, function()
        t:build({ clean = true, quiet = true, xcflags = flags })
        build_and_run_c(t, t:tmp("lj_t-udata-construction-roots"),
                        "vm/t-udata-construction-roots.c", {
          build = false,
          cflags = flags,
          timeout = "60s"
        })
      end)
    end
  })

  add({
    name = "m5_api_gc_handoffs",
    description = "public API string/key/environment root handoffs",
    run = function(t)
      local flags = build.assert_flag .. " -DLJ_TG_ROOT_TEST_HELPERS " ..
                    "-DLJ_API_ROOT_TEST_HELPERS -DLJ_GC2_TEST_HELPERS"
      build.with_default_build_restore(t, function()
        t:build({ clean = true, quiet = true, xcflags = flags })
        build_and_run_c(t, t:tmp("lj_t-api-gc-handoffs"),
                        "api/t-api-gc-handoffs.c", {
          build = false,
          cflags = flags,
          timeout = "30s"
        })
      end)
    end
  })

  add({
    name = "m5_lightuserdata_segment_map",
    description = "atomic lightuserdata prefix publication, identity and capacity",
    run = function(t)
      if not require("ffi").abi("64bit") or jit.os == "Windows" then
        print("M5 lightuserdata segment-map fixture requires 64-bit POSIX")
        return
      end
      local baseflags = build.assert_flag
      if jit.arch == "arm64" then
        baseflags = baseflags .. " -DLUAJIT_MT_ARM64_BOOTSTRAP " ..
          (jit.opt and "-DLUAJIT_MT_ARM64_JIT_EXPERIMENTAL" or
                       "-DLUAJIT_DISABLE_JIT")
      end
      local flags = baseflags .. " -DLJ_UDATA_TEST_HELPERS"
      build.with_default_build_restore(t, function()
        t:build({ clean = true, quiet = true, xcflags = flags })
        local fixture = t:tmp("lj_t-lightud-segment-map-race")
        t:cc(fixture, { t:path("tests", "api/t-lightud-segment-map-race.c") }, {
          cflags = flags, link_luajit = true,
          libs = require("suite_utils").luajit_fixture_libs({})
        })
        t:run({ fixture, t:path("tests", "api/t-lightud-segment-map-race.lua") }, {
          timeout = "60s", env = { LUA_PATH = runtime.lua_path(t) }
        })
      end, { xcflags = baseflags })
    end
  })
end
