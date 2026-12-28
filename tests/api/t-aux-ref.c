/* Public auxiliary references in an embedding host and its Lua workers. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

static int newref(lua_State *L)
{
  int top = lua_gettop(L);
  int ref = luaL_ref(L, lua_isnil(L, 1) ? LUA_REGISTRYINDEX : -2);
  assert(lua_gettop(L) == top - 1);
  lua_pushinteger(L, ref);
  return 1;
}

static int getref(lua_State *L)
{
  lua_rawgeti(L, lua_isnil(L, 1) ? LUA_REGISTRYINDEX : 1,
              (int)luaL_checkinteger(L, 2));
  return 1;
}

static int unref(lua_State *L)
{
  int top = lua_gettop(L);
  luaL_unref(L, lua_isnil(L, 1) ? LUA_REGISTRYINDEX : -2,
             (int)luaL_checkinteger(L, 2));
  assert(lua_gettop(L) == top);
  return 0;
}

static void suspended(lua_State *L)
{
  lua_State *co = lua_newthread(L);
  int ref;
  lua_newtable(co);
  lua_pushliteral(co, "suspended");
  ref = luaL_ref(co, -2);
  assert(ref > 0 && lua_gettop(co) == 1);
  lua_rawgeti(co, 1, ref);
  assert(strcmp(lua_tostring(co, -1), "suspended") == 0);
  lua_pop(co, 1);
  luaL_unref(co, 1, ref);
  lua_pop(L, 1);
}

typedef struct HostAlloc {
  size_t growth;
  size_t reject;
} HostAlloc;

static void *host_alloc(void *data, void *ptr, size_t old, size_t size)
{
  HostAlloc *host = (HostAlloc *)data;
  if (!size) {
    free(ptr);
    return NULL;
  }
  if (size > old) {
    host->growth++;
    if (host->reject && host->growth >= host->reject)
      return NULL;
  }
  return realloc(ptr, size);
}

static int issue(lua_State *L)
{
  int ref;
  lua_getglobal(L, "refs");
  lua_pushinteger(L, 42);
  ref = luaL_ref(L, -2);
  lua_pushinteger(L, ref);
  return 1;
}

static void allocation_failure(size_t skip)
{
  HostAlloc host = { 0, 0 };
  lua_State *L = lua_newstate(host_alloc, &host);
  int issued = 0, status;
  assert(L);
  lua_newtable(L);
  lua_setglobal(L, "refs");
  lua_register(L, "issue", issue);
  lua_pushnil(L);
  host.reject = host.growth + 1;
  assert(luaL_ref(L, LUA_REGISTRYINDEX) == LUA_REFNIL);
  luaL_unref(L, LUA_REGISTRYINDEX, LUA_NOREF);
  luaL_unref(L, LUA_REGISTRYINDEX, LUA_REFNIL);
  host.reject = host.growth + skip;
  do {
    lua_getglobal(L, "issue");
    status = lua_pcall(L, 0, 1, 0);
    if (!status) {
      issued++;
      assert(lua_tointeger(L, -1) == issued);
    }
    lua_pop(L, 1);
  } while (!status && issued < 100000);
  assert(status == LUA_ERRMEM);
  host.reject = 0;
  lua_getglobal(L, "issue");
  assert(lua_pcall(L, 0, 1, 0) == 0);
  assert(lua_tointeger(L, -1) == issued + 1);
  lua_close(L);
}

int main(int argc, char **argv)
{
  lua_State *L;
  int status;
  if (argc > 1 && strcmp(argv[1], "allocfail") == 0) {
    size_t skip;
    for (skip = 1; skip <= 5; skip++) allocation_failure(skip);
    return 0;
  }
  L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  suspended(L);
  lua_register(L, "newref", newref);
  lua_register(L, "getref", getref);
  lua_register(L, "unref", unref);
  lua_pushboolean(L, argc == 1 || strcmp(argv[1], "serial") != 0);
  lua_setglobal(L, "concurrent");
  status = luaL_dofile(L, "tests/api/t-aux-ref.lua");
  if (status) fprintf(stderr, "%s\n", lua_tostring(L, -1));
  lua_close(L);
  return status != 0;
}
