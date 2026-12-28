/* A completed stop must leave a subsequently installed Lua callback live. */
#include <assert.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"
#include "lj_err.h"
#include "lj_safepoint.h"
#include "lj_str.h"
#include "lj_tg.h"

static atomic_int paused, release_stop;
static _Thread_local int hold_stop;

uint32_t __real_lj_profile_stop_hs(lua_State *L);

uint32_t __wrap_lj_profile_stop_hs(lua_State *L)
{
  uint32_t actions = __real_lj_profile_stop_hs(L);
  if (hold_stop) {
    hold_stop = 0;
    lj_native_enter(L2TG(L));
    atomic_store(&paused, 1);
    while (!atomic_load(&release_stop)) sched_yield();
    actions |= lj_native_leave(L);
  }
  return actions;
}

static int hold(lua_State *L)
{
  (void)L;
  hold_stop = 1;
  return 0;
}

static int stopped(lua_State *L)
{
  lua_pushboolean(L, atomic_load(&paused));
  return 1;
}

static int release(lua_State *L)
{
  (void)L;
  atomic_store(&release_stop, 1);
  return 0;
}

static int poke(lua_State *L)
{
  (void)L;
  assert(raise(SIGPROF) == 0);
  return 0;
}

/* Fail only the VM-state string lookup on the hidden callback coroutine. */
static lua_State *setup_caller;
GCstr *__real_lj_str_new(lua_State *L, const char *s, size_t len);

GCstr *__wrap_lj_str_new(lua_State *L, const char *s, size_t len)
{
  if (setup_caller && L != setup_caller && len == 1) {
    setup_caller = NULL;
    lj_err_mem(L);
  }
  return __real_lj_str_new(L, s, len);
}

static int poke_fail(lua_State *L)
{
  setup_caller = L;
  return poke(L);
}

static void check_setup_error(void)
{
  lua_State *L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  lua_register(L, "poke_fail", poke_fail);
  lua_register(L, "poke", poke);
  assert(luaL_dostring(L,
    "p=require('jit.profile'); seen=0; "
    "p.start('i1000000', function() seen=seen+1 end)") == 0);
  assert(luaL_loadstring(L, "poke_fail(); local n=0; for i=1,128 do n=n+i end; return n") == 0);
  assert(lua_pcall(L, 0, 1, 0) == LUA_ERRMEM);
  assert(!setup_caller && lua_gettop(L) == 1);
  assert(lua_type(L, -1) == LUA_TSTRING);
  assert(strcmp(lua_tostring(L, -1), "not enough memory") == 0);
  lua_pop(L, 1);
  assert(luaL_dostring(L,
    "assert(seen==0); poke(); local n=0; for i=1,128 do n=n+i end; "
    "assert(seen==1); p.stop()") == 0);
  lua_close(L);
}

static int stop_c(lua_State *L)
{
  luaJIT_profile_stop(L);
  return 0;
}

static void check(int active)
{
  lua_State *L = luaL_newstate();
  int status;
  assert(L);
  luaL_openlibs(L);
  lua_register(L, "hold_stop", hold);
  lua_register(L, "stopped", stopped);
  lua_register(L, "release_stop", release);
  lua_register(L, "poke", poke);
  lua_register(L, "stop_c", stop_c);
  lua_pushboolean(L, active);
  lua_setglobal(L, "start_first");
  atomic_store(&paused, 0);
  atomic_store(&release_stop, 0);
  status = luaL_dostring(L,
    "local th, p = require('threading'), require('jit.profile')\n"
    "collectgarbage('stop')\n"
    "if start_first then p.start('i1000000', function() end) end\n"
    "local w = assert(th.spawn(function() hold_stop(); p.stop(); return true end))\n"
    "while not stopped() do end\n"
    "local seen, weak = 0, setmetatable({}, {__mode='v'})\n"
    "local function install()\n"
    "  local function cb() seen=seen+1; weak[2]=coroutine.running() end\n"
    "  weak[1] = cb; p.start('i1000000', cb)\n"
    "end\n"
    "install(); release_stop()\n"
    "local ok, result=w:join(10); assert(ok and result)\n"
    "local function drive() poke(); local n=0; for i=1,128 do n=n+i end end\n"
    "drive(); assert(seen==1, 'a previous stop cleared the new callback')\n"
    "collectgarbage('restart'); collectgarbage('collect')\n"
    "assert(weak[1] and weak[2]); drive(); assert(seen==2)\n"
    "stop_c(); collectgarbage('collect'); collectgarbage('collect')\n"
    "assert(weak[1]==nil and weak[2]==nil, 'stopped callback still rooted')\n"
    "local fresh=0\n"
    "p.start('i1000000', function()\n"
    "  p.start('i1000000', function() fresh=fresh+1 end)\n"
    "  error('error in the previous callback')\n"
    "end)\n"
    "drive(); drive(); assert(fresh==1); p.stop()");
  if (status) fprintf(stderr, "%s\n", lua_tostring(L, -1));
  assert(status == 0);
  lua_close(L);
}

int main(void)
{
  check_setup_error();
  check(0);
  check(1);
  puts("t-profile-callback-roots OK");
  return 0;
}
