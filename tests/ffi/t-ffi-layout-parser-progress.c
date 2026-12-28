/* Suspend an actual cdef after its provisional definition becomes visible
** to the parser. Public layout readers must still see the previous type. */
#include <assert.h>
#include <sched.h>
#include <stdio.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "lj_ctype.h"
#include "lj_gc.h"
#include "../lib/lua_fixture_helpers.h"

static uint32_t stage, target, provisional_field;
static uint32_t callback_stage;

CType *__real_lj_ctype_publish(CTState *cts, CTypeID id, CType *src);
CType *__wrap_lj_ctype_publish(CTState *cts, CTypeID id, CType *src)
{
  CType *ct = __real_lj_ctype_publish(cts, id, src);
  if (id == la_load32_acq(&target) && ctype_size_acq(ct) == 4 &&
      la_load32_acq(&stage) == 0) {
    la_store32_rel(&provisional_field, ctype_sib_acq(ct));
    la_store32_rel(&stage, 1);
    while (la_load32_acq(&stage) == 1)
      sched_yield();
  }
  return ct;
}

void __real_lj_gc_pubroot(lua_State *L, cTValue *tv);
void __wrap_lj_gc_pubroot(lua_State *L, cTValue *tv)
{
  __real_lj_gc_pubroot(L, tv);
  if (la_load32_acq(&callback_stage) == 1 && tvisthread(tv)) {
    CTState *cts = ctype_ctsG(G(L));
    lua_State **owners = ctype_cb_owner_acq(cts);
    CTypeID1 *ids = ctype_cb_cbid_acq(cts);
    MSize slot, size = ctype_cb_sizeid_acq(cts);
    for (slot = 0; slot < size; slot++) {
      if (ctype_cb_owner_slot_acq(owners, slot) == threadV(tv) &&
	  ctype_cb_cbid_slot_acq(ids, slot) == 0) {
	/* The carrier is published. The callback's function and signature
	** will be installed only after this real slot reservation returns. */
	la_store32_rel(&callback_stage, 2);
	while (la_load32_acq(&callback_stage) == 2)
	  sched_yield();
	break;
      }
    }
  }
}

static int arm_callback(lua_State *L)
{
  UNUSED(L);
  la_store32_rel(&callback_stage, 1);
  return 0;
}

static int wait_for_callback(lua_State *L)
{
  UNUSED(L);
  while (la_load32_acq(&callback_stage) < 2)
    sched_yield();
  return 0;
}

static int release_callback(lua_State *L)
{
  UNUSED(L);
  assert(la_load32_acq(&callback_stage) == 2);
  la_store32_rel(&callback_stage, 3);
  return 0;
}

static int wait_for_parser(lua_State *L)
{
  while (!la_load32_acq(&stage)) sched_yield();
  lua_pushinteger(L, la_load32_acq(&provisional_field));
  return 1;
}

static int release_parser(lua_State *L)
{
  UNUSED(L);
  assert(la_load32_acq(&stage) == 1);
  la_store32_rel(&stage, 2);
  return 0;
}

static int watch_type(lua_State *L)
{
  la_store32_rel(&target, (uint32_t)luaL_checkinteger(L, 1));
  la_store32_rel(&stage, 0);
  return 0;
}

int main(void)
{
  lua_State *L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  lua_register(L, "wait_for_parser", wait_for_parser);
  lua_register(L, "release_parser", release_parser);
  lua_register(L, "watch_type", watch_type);
  lua_register(L, "arm_callback", arm_callback);
  lua_register(L, "wait_for_callback", wait_for_callback);
  lua_register(L, "release_callback", release_callback);
  ljt_lua_dostring(L,
    "local ffi, th = require('ffi'), require('threading')\n"
    "if jit then jit.off() end\n"
    "ffi.cdef('struct layout_ready { char a; struct { double b; }; }; enum { LAYOUT_CONST = 123 }; typedef enum { LAYOUT_ENUM_A = 7, LAYOUT_ENUM_B = 11 } layout_enum_t; int abs(int); typedef int (*layout_callback_t)(int);')\n"
    "ffi.cdef('typedef int layout_matrix_t[2][3]; typedef int layout_aligned_t __attribute__((aligned(16))); typedef int layout_vla_t[?];')\n"
    "ffi.cdef('typedef int layout_fn(int, int); typedef layout_fn *layout_fn_ptr;')\n"
    "local fn_ptr = ffi.typeof('layout_fn_ptr')\n"
    "local ready = ffi.typeof('struct layout_ready')\n"
    "local ready_obj = ffi.new(ready)\n"
    "local ready_ptr = ffi.cast('struct layout_ready *', ready_obj)\n"
    "local enum_type = ffi.typeof('layout_enum_t')\n"
    "local enum_value = ffi.cast(enum_type, 7)\n"
    "local callback_type = ffi.typeof('layout_callback_t')\n"
    "for n = 1, 2 do\n"
    "  local name = 'struct layout_pending_'..n\n"
    "  ffi.cdef(name..';')\n"
    "  local pending = ffi.typeof(name)\n"
    "  local backing = ffi.new('int[1]', 37)\n"
    "  local pending_ptr = ffi.cast(name..' *', backing)\n"
    "  watch_type(tonumber(pending))\n"
    "  local len = 733 + n; local alias = 'layout_array_'..n\n"
    "  local src = 'typedef int '..alias..'['..len..']; '..name..' { int x; };'..(n == 1 and '@' or '')\n"
    "  local w = th.spawn(function(src)\n"
    "    local ok = pcall(require('ffi').cdef, src); return ok\n"
    "  end, src)\n"
    "  local field = wait_for_parser()\n"
    "  assert(field > tonumber(pending))\n"
    "  assert(ffi.typeinfo(field) == nil and ffi.typeinfo(1000000000) == nil)\n"
    "  local ti = ffi.typeinfo(tonumber(pending))\n"
    "  assert(ti.size == nil and ti.sib == nil)\n"
    "  assert(ffi.typeinfo(tonumber(ready)).size == 16)\n"
    "  local fn, other_fn = ffi.typeof('layout_fn'), ffi.typeof('layout_fn')\n"
    "  assert(fn ~= other_fn and not ffi.istype(fn, other_fn))\n"
    "  local p = ffi.typeof('layout_fn *'); assert(p ~= ffi.typeof('layout_fn *'))\n"
    "  local q = ffi.typeof('const layout_fn *'); assert(q ~= ffi.typeof('const layout_fn *'))\n"
    "  assert(ffi.typeinfo(tonumber(fn)).size == 2 and ffi.istype(q, p))\n"
    "  assert(not pcall(ffi.typeof, 'layout_fn[2]'))\n"
    "  assert(fn_ptr == ffi.typeof('layout_fn_ptr') and ffi.istype(fn_ptr, p))\n"
    "  local fresh_cb = ffi.cast(p, function(a, b) return a - b end)\n"
    "  assert(fresh_cb(45, 3) == 42)\n"
    "  local matrix_type = ffi.typeof('const layout_matrix_t')\n"
    "  local matrix = matrix_type({{7,8,9}, {4,5,6}})\n"
    "  assert(matrix[1][1] == 5 and not pcall(function() matrix[0][0] = 1 end))\n"
    "  assert(ffi.alignof('const layout_aligned_t') == 16)\n"
    "  local vla = ffi.typeof('volatile layout_vla_t')\n"
    "  assert(ffi.C.abs(-7) == 7)\n"
    "  assert(ffi.C.LAYOUT_CONST == 123)\n"
    "  assert(ffi.sizeof(ready) == 16 and ffi.alignof(ready) == 8)\n"
    "  assert(ffi.offsetof(ready, 'b') == 8)\n"
    "  assert(ffi.sizeof('struct layout_ready') == 16)\n"
    "  assert(ffi.alignof('struct layout_ready') == 8)\n"
    "  assert(ffi.offsetof('struct layout_ready', 'b') == 8)\n"
    "  assert(ffi.sizeof(name) == nil and ffi.offsetof(name, 'x') == nil)\n"
    "  assert(ffi.sizeof(pending) == nil)\n"
    "  assert(ffi.offsetof(pending, 'x') == nil)\n"
    "  ready_obj.b = 15 + n\n"
    "  assert(ready_ptr.b == 15 + n)\n"
    "  ready_ptr.a = 7 + n\n"
    "  assert(ready_obj.a == 7 + n)\n"
    "  local ok, msg = pcall(function() return pending_ptr.x end)\n"
    "  assert(not ok and msg:find(name, 1, true))\n"
    "  assert(tonumber(ffi.cast(enum_type, 'LAYOUT_ENUM_B')) == 11)\n"
    "  assert(enum_value == 'LAYOUT_ENUM_A' and not (enum_value == 'missing'))\n"
    "  ok, msg = pcall(ffi.cast, enum_type, 'missing')\n"
    "  assert(not ok and msg:find('enum', 1, true))\n"
    "  local cb = ffi.cast(callback_type, function(x) return x + 1 end)\n"
    "  assert(cb(41) == 42)\n"
    "  cb:set(function(x) return x + 2 end)\n"
    "  assert(cb(40) == 42)\n"
    "  cb:free()\n"
    "  assert(ffi.sizeof(ffi.new(ready)) == 16)\n"
    "  local arr = ffi.typeof('int['..len..']')\n"
    "  assert(ffi.sizeof(arr) == 4 * len); local a = ffi.new(arr)\n"
    "  a[0] = 130 + n; assert(a[0] == 130 + n)\n"
    "  local fresh = ffi.typeof('int['..(len + 50)..']')\n"
    "  local other = fresh(); other[1] = -n\n"
    "  assert(ffi.sizeof(other) == 4*(len+50) and other[1] == -n)\n"
    "  assert(ffi.istype(ready, ready_ptr) and not ffi.istype(arr, other))\n"
    "  assert(ffi.istype('const int *', ffi.cast('int *', a)))\n"
    "  release_parser()\n"
    "  local joined, committed = w:join(10)\n"
    "  assert(joined and committed == (n == 2))\n"
    "  assert(ffi.typeinfo(tonumber(fn)).size == 2 and fresh_cb(49, 7) == 42)\n"
    "  fresh_cb:free()\n"
    "  assert(tonumber(matrix_type) == tonumber(ffi.typeof('const int[2][3]')))\n"
    "  assert(tonumber(vla) == tonumber(ffi.typeof('volatile int[?]')))\n"
    "  assert(tonumber(arr) == tonumber(ffi.typeof('int['..len..']')))\n"
    "  assert(ffi.istype(arr, a) and a[0] == 130 + n)\n"
    "  assert(other[1] == -n and ffi.istype(fresh, other))\n"
    "  assert(pcall(ffi.typeof, alias) == committed)\n"
    "  ti = ffi.typeinfo(tonumber(pending))\n"
    "  if committed then\n"
    "    assert(ti.size == 4 and ti.sib == field)\n"
    "    assert(ffi.typeinfo(field).name == 'x')\n"
    "    assert(tonumber(ffi.typeof(alias)) == tonumber(arr))\n"
    "    assert(ffi.sizeof(pending) == 4 and ffi.offsetof(pending, 'x') == 0)\n"
    "    assert(pending_ptr.x == 37)\n"
    "  else\n"
    "    assert(ti.size == nil and ti.sib == nil and ffi.sizeof(pending) == nil)\n"
    "    assert(ffi.typeinfo(field) == nil)\n"
    "  end\n"
    "  collectgarbage()\n"
    "end\n"
    "local w = th.spawn(function(ct)\n"
    "  arm_callback()\n"
    "  local cb = require('ffi').cast(ct, function(x) return x + 3 end)\n"
    "  local n = cb(40); cb:free(); return n\n"
    "end, callback_type)\n"
    "wait_for_callback()\n"
    "local cb = ffi.cast(callback_type, function(x) return x + 2 end)\n"
    "assert(cb(40) == 42 and ffi.sizeof(ffi.new(ready)) == 16)\n"
    "cb:free()\n"
    "release_callback()\n"
    "local joined, n = w:join(10)\n"
    "assert(joined and n == 43)\n");
  lua_close(L);
  puts("t-ffi-layout-parser-progress OK");
  return 0;
}
