/* A traceback owns its source text before destination allocation can reenter. */
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lualib.h"
#include "lj_str.h"
#include "lj_thr.h"

static lua_State *source, *suspended, *busy;
static int resume_on_text, resumed;
static const char code[] =
  "local function deepest() coroutine.yield(89) end\n"
  "local function B() deepest() return 1 end\n"
  "local function A() B() return 2 end\nA()";
static const char expected[] =
  "context\nstack traceback:\n\t[C]: in function 'yield'"
  "\n\tframes.lua:1: in function 'deepest'\n\tframes.lua:2: in function 'B'"
  "\n\tframes.lua:3: in function 'A'\n\tframes.lua:4: in main chunk";

GCstr *__real_lj_str_new(lua_State *L, const char *buf, size_t len);
GCstr *__wrap_lj_str_new(lua_State *L, const char *buf, size_t len)
{
  size_t i;
  if (resume_on_text) {
    for (i = 0; i+1 < len; i++) {
      if (buf[i] == '\n' && buf[i+1] == '\t') {
        resume_on_text = 0;
        assert(lj_state_owner_acq(suspended) == 0);
        assert(lua_resume(suspended, 0) == 0);
        lua_gc(source, LUA_GCCOLLECT, 0);
        resumed++;
        break;
      }
    }
  }
  return __real_lj_str_new(L, buf, len);
}

static void make_source(const char *chunk)
{
  suspended = lua_newthread(source);
  assert(luaL_loadbuffer(suspended, chunk, strlen(chunk), "@frames.lua") == 0);
  assert(lua_resume(suspended, 0) == LUA_YIELD);
  assert(lua_tointeger(suspended, -1) == 89);
}

static void check_snapshot(int split, int reenter)
{
  lua_State *dest, *out;
  int top;
  source = luaL_newstate();
  assert(source);
  luaL_openlibs(source);
  make_source(code);
  dest = split ? luaL_newstate() : source;
  assert(dest);
  out = lua_newthread(dest);
  lua_pushinteger(out, 17);
  top = lua_gettop(dest);
  resumed = 0;
  resume_on_text = reenter;
  luaL_traceback(out, suspended, "context", 0);
  assert(lua_gettop(out) == 2 && lua_tointeger(out, 1) == 17);
  assert(strcmp(lua_tostring(out, 2), expected) == 0);
  assert(lua_gettop(dest) == top && lj_state_owner_acq(out) == 0);
  assert(resumed == reenter && !resume_on_text);
  assert(lua_status(suspended) == (reenter ? 0 : LUA_YIELD));
  assert(lj_state_owner_acq(suspended) == 0);
  if (!reenter) {
    luaL_traceback(suspended, suspended, NULL, INT_MIN);
    assert(strcmp(lua_tostring(suspended, -1), "stack traceback:") == 0);
    lua_pop(suspended, 1);
    luaL_traceback(suspended, suspended, NULL, 3);
    assert(strcmp(lua_tostring(suspended, -1), "stack traceback:"
      "\n\tframes.lua:3: in function 'A'\n\tframes.lua:4: in main chunk") == 0);
    assert(lua_tointeger(suspended, 1) == 89);
  }
  if (split) lua_close(dest);
  lua_close(source);
}

static void check_long_and_deep(void)
{
  const char *trace;
  char name[2049], chunk[6400];
  memset(name, 'q', sizeof(name)-1);
  name[sizeof(name)-1] = '\0';
  snprintf(chunk, sizeof(chunk), "local function %s(n) if n==0 then "
           "coroutine.yield(89) else %s(n-1) end return n end\n%s(32)",
           name, name, name);
  source = luaL_newstate();
  assert(source);
  luaL_openlibs(source);
  make_source(chunk);
  luaL_traceback(source, suspended, NULL, 0);
  trace = lua_tostring(source, -1);
  assert(strlen(trace) > 30000 && strstr(trace, name) && strstr(trace, "\n\t..."));
  assert(lua_gettop(suspended) == 1 && lua_status(suspended) == LUA_YIELD);
  lua_close(source);
}

static int busy_trace(lua_State *L)
{
  luaL_traceback(busy, L, "prefix", 0);
  return 0;
}

static void check_busy(void)
{
  lua_State *L = luaL_newstate();
  assert(L);
  busy = lua_newthread(L);
  lua_pushinteger(busy, 57);
  lj_state_owner_rel(busy, lj_thr_current_id(G(L))+1000);
  lua_pushcfunction(L, busy_trace);
  assert(lua_pcall(L, 0, 0, 0) == LUA_ERRRUN);
  assert(strstr(lua_tostring(L, -1), "thread busy"));
  lj_state_owner_rel(busy, 0);
  assert(lua_gettop(busy) == 1 && lua_tointeger(busy, -1) == 57);
  lua_close(L);
}

int main(void)
{
  check_snapshot(0, 0);
  check_snapshot(0, 1);
  check_snapshot(1, 0);
  check_snapshot(1, 1);
  check_long_and_deep();
  check_busy();
  puts("t-api-traceback OK");
  return 0;
}
