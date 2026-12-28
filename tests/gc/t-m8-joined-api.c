/* Stock-compatible host calls after joining the thread that owned the VM. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

#if defined(__linux__)
enum Entry {
  FULL_GC, STEP_GC, ALLOCATE, PCALL, CPCALL, LOAD, RESUME, SETMODE,
  CALLBACK_INT, CALLBACK_MIXED, HOOK_CALL, HOOK_LINE, HOOK_COUNT, HOOK_RETURN,
  ENTRY_COUNT
};

typedef struct Host {
  lua_State *L, *co;
  enum Entry entry;
  int nested, finalized;
  int (*integer_cb)(int, int);
  double (*mixed_cb)(double, int, double, int);
} Host;

static int hook_events;

static void observe_hook(lua_State *L, lua_Debug *ar)
{
  (void)L;
  hook_events |= 1 << ar->event;
}

static void save_callbacks(lua_State *L, Host *host)
{
  lua_pushlightuserdata(L, &host->integer_cb);
  lua_setglobal(L, "integer_result");
  lua_pushlightuserdata(L, &host->mixed_cb);
  lua_setglobal(L, "mixed_result");
  assert(luaL_dostring(L,
    "local ffi = require('ffi')\n"
    "calls = 0\n"
    "local function enter()\n"
    "  calls = calls + 1\n"
    "  collectgarbage('step', 2)\n"
    "  local co, main = coroutine.running()\n"
    "  return co == nil or main\n"
    "end\n"
    "local it = ffi.typeof('int (*)(int, int)')\n"
    "local ft = ffi.typeof('double (*)(double, int, double, int)')\n"
    "hold_i = ffi.cast(it, function(a,b) return enter() and a+2*b or -1 end)\n"
    "hold_f = ffi.cast(ft, function(a,b,c,d)\n"
    "  return enter() and a+2*b+4*c+8*d or -1\n"
    "end)\n"
    "ffi.cast(ffi.typeof('$ *', it), integer_result)[0] = hold_i\n"
    "ffi.cast(ffi.typeof('$ *', ft), mixed_result)[0] = hold_f\n") == 0);
  assert(host->integer_cb && host->mixed_cb);
}

static int finalize(lua_State *L)
{
  Host *host = *(Host **)lua_touserdata(L, 1);
  assert(++host->finalized == 1);
  return 0;
}

static void *create_state(void *arg)
{
  Host *host = (Host *)arg;
  lua_State *L = host->L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  if (host->entry == CALLBACK_INT || host->entry == CALLBACK_MIXED)
    save_callbacks(L, host);
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSTOP, 0);
  host->co = lua_newthread(L);
  assert(luaL_loadstring(host->co, "return 6*7") == 0);
  assert(luaL_loadstring(L, "return 6*7") == 0);
  *(Host **)lua_newuserdata(L, sizeof(Host *)) = host;
  lua_newtable(L);
  lua_pushcfunction(L, finalize);
  lua_setfield(L, -2, "__gc");
  lua_setmetatable(L, -2);
  lua_pop(L, 1);
  if (host->entry == ALLOCATE) lua_gc(L, LUA_GCRESTART, 0);
  assert(!host->finalized);
  return NULL;
}

static int called_by_host(lua_State *L)
{
  Host *host = (Host *)lua_touserdata(L, 1);
  assert(host && host->L == L);
  lua_pushinteger(L, 42);
  lua_setglobal(L, "host_value");
  return 0;
}

static void use_state(Host *host)
{
  lua_State *L = host->L;
  unsigned i;
  switch (host->entry) {
  case FULL_GC:
    lua_gc(L, LUA_GCCOLLECT, 0);
    assert(host->finalized);
    break;
  case STEP_GC:
    for (i = 0; i < 512 && !host->finalized; i++)
      lua_gc(L, LUA_GCSTEP, 64);
    assert(host->finalized);
    break;
  case ALLOCATE:
    for (i = 0; i < 16384 && !host->finalized; i++) {
      lua_createtable(L, 64, 2);
      lua_pushinteger(L, i);
      lua_rawseti(L, -2, 1);
      lua_rawgeti(L, -1, 1);
      assert(lua_tointeger(L, -1) == (lua_Integer)i);
      lua_pop(L, 2);
    }
    assert(host->finalized);
    break;
  case PCALL:
    assert(lua_pcall(L, 0, 1, 0) == 0);
    assert(lua_tointeger(L, -1) == 42);
    break;
  case CPCALL:
    assert(lua_cpcall(L, called_by_host, host) == 0);
    lua_getglobal(L, "host_value");
    assert(lua_tointeger(L, -1) == 42);
    break;
  case LOAD:
    assert(luaL_loadstring(L, "error('joined host')") == 0);
    assert(lua_pcall(L, 0, 0, 0) == LUA_ERRRUN);
    assert(strstr(lua_tostring(L, -1), "joined host"));
    lua_pop(L, 1);
    assert(lua_pcall(L, 0, 1, 0) == 0);
    assert(lua_tointeger(L, -1) == 42);
    break;
  case RESUME:
    assert(lua_resume(host->co, 0) == 0);
    lua_xmove(host->co, L, 1);
    assert(lua_tointeger(L, -1) == 42);
    break;
  case SETMODE:
    assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE|LUAJIT_MODE_OFF) == 1);
    assert(luaL_dostring(L, "assert(not jit.status())") == 0);
    assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE|LUAJIT_MODE_ON) == 1);
    assert(luaL_dostring(L, "local ffi = require('ffi'); "
			     "return ffi.new('int[1]', 42)[0]") == 0);
    assert(lua_tointeger(L, -1) == 42);
    break;
  case HOOK_CALL:
  case HOOK_LINE:
  case HOOK_COUNT:
  case HOOK_RETURN: {
    static const int masks[] = { LUA_MASKCALL, LUA_MASKLINE, LUA_MASKCOUNT,
                                 LUA_MASKRET };
    int mask = masks[host->entry - HOOK_CALL];
    hook_events = 0;
    assert(lua_sethook(L, observe_hook, mask, 1));
    assert(lua_gethook(L) == observe_hook && lua_gethookmask(L) == mask);
    assert(lua_pcall(L, 0, 1, 0) == 0 && lua_tointeger(L, -1) == 42);
    assert(hook_events & mask);
    assert(lua_sethook(L, NULL, 0, 0));
    break;
  }
  case CALLBACK_INT:
  case CALLBACK_MIXED:
    /* The host calls the saved machine address before using any Lua API on
    ** this heap. Verify both the register arguments and the Lua thread. */
    errno = EDOM;
    if (host->entry == CALLBACK_INT)
      assert(host->integer_cb(10, 16) == 42);
    else
      assert(host->mixed_cb(1.5, 7, 3.25, 11) == 116.5);
    assert(errno == EDOM);
    lua_getglobal(L, "calls");
    assert(lua_tointeger(L, -1) == 1);
    break;
  default:
    assert(0);
  }
}

static int use_inside_other_state(lua_State *outer)
{
  use_state((Host *)lua_touserdata(outer, 1));
  return 0;
}

static void *relay_state(void *arg)
{
  Host *host = (Host *)arg;
  if (host->nested) {
    lua_State *outer = luaL_newstate();
    assert(outer);
    lua_pushliteral(outer, "outer stack");
    assert(lua_cpcall(outer, use_inside_other_state, host) == 0);
    assert(lua_gettop(outer) == 1 &&
	   strcmp(lua_tostring(outer, 1), "outer stack") == 0);
    lua_close(outer);
  } else {
    use_state(host);
  }
  return NULL;
}
#endif

int main(void)
{
#if defined(__linux__)
  int entry, nested;
  for (entry = 0; entry < ENTRY_COUNT; entry++) {
    for (nested = 0; nested < 2; nested++) {
      pthread_t thread;
      Host host = { .entry = (enum Entry)entry, .nested = nested };
      assert(pthread_create(&thread, NULL, create_state, &host) == 0);
      assert(pthread_join(thread, NULL) == 0);
      assert(pthread_create(&thread, NULL, relay_state, &host) == 0);
      assert(pthread_join(thread, NULL) == 0);
      /* A third host adopts the same heap after the relay has exited. */
      assert(luaL_dostring(host.L, "return 40+2") == 0);
      assert(lua_tointeger(host.L, -1) == 42);
      lua_close(host.L);
      assert(host.finalized == 1);
    }
  }
#endif
  puts("t-m8-joined-api OK");
  return 0;
}
