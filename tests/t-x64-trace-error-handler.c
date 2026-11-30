/* Retain the C protected call's error function across JIT exits and GC. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

static int store(lua_State *L)
{
  int i = (int)lua_tointeger(L, 2);
  lua_pushinteger(L, i);
  lua_rawseti(L, 1, i);
  lua_pushinteger(L, i);
  return 1;
}

static int handle(lua_State *L)
{
  assert(lua_gettop(L) == 1 && strcmp(lua_tostring(L, 1), "sentinel") == 0);
  lua_pushliteral(L, "handled");
  return 1;
}

static void check(const char *loop, int handler, int jit)
{
  char script[512];
  const char *expected = handler ? "handled" : "sentinel";
  lua_State *L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  lua_register(L, "store", store);
  assert(luaL_dostring(L, jit ? "jit.on()" : "jit.off()") == 0);
  snprintf(script, sizeof(script),
           "local function run() local a,t={},{} "
           "for i=1,2048 do %s end end; run(); "
           "if jit.status() then assert(require('jit.util').traceinfo(1)) end; "
           "error('sentinel',0)", loop);
  lua_pushliteral(L, "outer");
  lua_pushcfunction(L, handle);
  assert(luaL_loadstring(L, script) == 0);
  assert(lua_pcall(L, 0, 0, handler ? 2 : 0) == LUA_ERRRUN);
  assert(lua_gettop(L) == 3 && strcmp(lua_tostring(L, -1), expected) == 0);
  assert(strcmp(lua_tostring(L, 1), "outer") == 0 && lua_iscfunction(L, 2));
  lua_settop(L, 0);
  assert(luaL_dostring(L, "return 6*7") == 0 && lua_tointeger(L, -1) == 42);
  lua_close(L);
}

int main(void)
{
  int jit, handler;
  for (jit = 0; jit < 2; jit++) {
    for (handler = 0; handler < 2; handler++) {
      check("a[i]=store(t,i)", handler, jit);
      check("a[i]={i}", handler, jit);
    }
  }
  return 0;
}
