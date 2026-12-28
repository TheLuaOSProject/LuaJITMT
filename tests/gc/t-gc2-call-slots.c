/* A collection or native park can be followed by a wider stack scan. */
#include <assert.h>
#include <stdio.h>

#include "lj_state.h"
#include "../lib/lua_fixture_helpers.h"

/* A popped value can outlive the frame which created it. Put the slot past
** every caller frame, where a parked root scan will deliberately stop short. */
static ptrdiff_t tail;

static int seed_tail(lua_State *L)
{
  assert(lua_checkstack(L, 192));
  lua_settop(L, 128);
  lua_pushfstring(L, "dropped-%p", (void *)L);
  tail = savestack(L, L->top - 1);
  lua_settop(L, 0);
  assert(tvisstr(restorestack(L, tail)));
  return 0;
}

static int check_tail(lua_State *L)
{
  TValue *slot = restorestack(L, tail);
  assert(slot > L->top && slot < tvref(L->maxstack));
  if (lua_toboolean(L, 1))
    assert(tvisnil(slot));
  else
    assert(tvisstr(slot));
  return 0;
}

static int check_slots(lua_State *L)
{
  ptrdiff_t offset;
  TValue *scratch;
  int collect = lua_toboolean(L, 2), clear = lua_toboolean(L, 3);
  assert(lua_gettop(L) == 3 && lua_istable(L, 1));
  assert(lua_checkstack(L, 192));
  lua_settop(L, 128);
  lua_pushvalue(L, 1);
  offset = savestack(L, L->top - 1);
  lua_settop(L, 3);
  assert(tvistab(restorestack(L, offset)));
  (void)lua_gc(L, collect ? LUA_GCCOLLECT : LUA_GCSTEP, 1);
  scratch = restorestack(L, offset);
  assert(scratch >= L->top && scratch < tvref(L->maxstack));
  if (clear)
    assert(tvisnil(scratch));
  else
    assert(tvistab(scratch) && tabV(scratch) == tabV(L->base));
  assert(lua_gettop(L) == 3 && lua_istable(L, 1));
  lua_pushvalue(L, 1);
  return 1;
}

static int nested_call(lua_State *L)
{
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  ljt_lua_pcall(L, 1, 0, "nested collection");
  return 0;
}

static void check_state(lua_State *L)
{
  lua_register(L, "check_slots", check_slots);
  lua_register(L, "nested_call", nested_call);
  lua_register(L, "seed_tail", seed_tail);
  lua_register(L, "check_tail", check_tail);
  ljt_lua_dostring(L,
    "local th = require('threading')\n"
    "local ch, guard = th.channel(1), {token = 93}\n"
    "local function read() return guard.token end\n"
    "local function park(clear, ...)\n"
    "  seed_tail()\n"
    "  local value, why = ch:recv(...)\n"
    "  check_tail(clear)\n"
    "  assert(value == nil and why == 'timeout' and read() == 93)\n"
    "  assert(ch:send(guard))\n"
    "  seed_tail()\n"
    "  local ok, reason = ch:send(guard, 0.005)\n"
    "  check_tail(clear)\n"
    "  assert(ok == nil and reason == 'timeout' and ch:recv() == guard)\n"
    "  seed_tail()\n"
    "  th.sleep(0)\n"
    "  check_tail(clear)\n"
    "end\n"
    "park(true, 0.005)\n"
    "nested_call(function() park(false, 0.005) end, false)\n"
    "local function fixed(collect, clear)\n"
    "  local obj, guard = {}, {token = 93}\n"
    "  local function read() return guard.token end\n"
    "  local result = check_slots(obj, collect, clear)\n"
    "  assert(result == obj and read() == 93)\n"
    "end\n"
    "local stripped = assert(loadstring(string.dump(fixed, true)))\n"
    "for _, collect in ipairs({false, true}) do\n"
    "  fixed(collect, true)\n"
    "  stripped(collect, true)\n"
    "  nested_call(function(mode) fixed(mode, false) end, collect)\n"
    "  local a = {{}, collect, false}\n"
    "  local result = check_slots(unpack(a))\n"
    "  assert(result == a[1])\n"
    "end\n"
    "local ffi = require('ffi')\n"
    "ffi.cdef[[void qsort(void *, size_t, size_t,\n"
    "  int (*)(const void *, const void *));]]\n"
    "local cmp = ffi.cast('int (*)(const void *, const void *)', function(a, b)\n"
    "  fixed(true, false)\n"
    "  return ffi.cast('const int32_t *', a)[0] - ffi.cast('const int32_t *', b)[0]\n"
    "end)\n"
    "local values = ffi.new('int32_t[2]', 9, 2)\n"
    "ffi.C.qsort(values, 2, ffi.sizeof('int32_t'), cmp)\n"
    "assert(values[0] == 2 and values[1] == 9)\n"
    "cmp:free()");
}

int main(void)
{
  lua_State *outer = ljt_lua_newstate_openlibs();
  lua_State *inner = ljt_lua_newstate_openlibs();
  check_state(outer);
  check_state(inner);
  lua_close(inner);
  lua_close(outer);
  puts("t-gc2-call-slots OK");
  return 0;
}
