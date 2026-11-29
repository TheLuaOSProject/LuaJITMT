/* Drive automatic GC using one allocating public API at a time. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

enum Constructor {
  TABLE, USERDATA, CLOSURE, THREAD, LSTRING, STRING, FSTRING, KIND_COUNT
};
enum Caller { DIRECT, CALLBACK, SUSPENDED };
typedef struct Probe {
  lua_State *target;
  enum Constructor kind;
  unsigned finalized;
} Probe;

static int finalize(lua_State *L)
{
  Probe *p = *(Probe **)lua_touserdata(L, 1);
  assert(++p->finalized == 1);
  return 0;
}

static int upvalue(lua_State *L)
{
  lua_pushvalue(L, lua_upvalueindex(1));
  return 1;
}

static void allocate(lua_State *L, enum Constructor kind, int i)
{
  switch (kind) {
  case TABLE:
    lua_createtable(L, 64, 2);
    assert(lua_istable(L, -1));
    break;
  case USERDATA: {
    int *v = (int *)lua_newuserdata(L, 96);
    *v = i;
    assert(lua_touserdata(L, -1) == v && *v == i);
    break;
  }
  case CLOSURE:
    lua_pushinteger(L, i);
    lua_pushcclosure(L, upvalue, 1);
    assert(lua_tocfunction(L, -1) == upvalue);
    break;
  case THREAD: {
    lua_State *co = lua_newthread(L);
    assert(co && lua_tothread(L, -1) == co && lua_gettop(co) == 0);
    break;
  }
  default: {
    char s[48];
    size_t len = (size_t)snprintf(s, sizeof(s), "api-allocation-%d", i);
    size_t actual;
    const char *str;
    if (kind == LSTRING) lua_pushlstring(L, s, len);
    else if (kind == STRING) lua_pushstring(L, s);
    else lua_pushfstring(L, "api-allocation-%d", i);
    str = lua_tolstring(L, -1, &actual);
    assert(str && actual == len && memcmp(str, s, len) == 0);
    break;
  }
  }
  lua_pop(L, 1);
}

static void run_allocations(lua_State *L, Probe *p)
{
  lua_State *target = p->target ? p->target : L;
  int i, top = lua_gettop(target);
  for (i = 0; i < 128; i++) allocate(target, p->kind, i);
  assert(p->finalized == 0);
  lua_gc(L, LUA_GCRESTART, 0);
  for (; i < 16384 && !p->finalized; i++) allocate(target, p->kind, i);
  assert(p->finalized == 1 && lua_gettop(target) == top);
}

static int call_allocations(lua_State *L)
{
  run_allocations(L, (Probe *)lua_touserdata(L, 1));
  return 0;
}

static void check(enum Constructor kind, enum Caller caller)
{
  Probe p = { NULL, kind, 0 };
  lua_State *L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  if (caller == SUSPENDED) {
    p.target = lua_newthread(L);
    lua_pushliteral(p.target, "retained");
  }
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSTOP, 0);
  *(Probe **)lua_newuserdata(L, sizeof(Probe *)) = &p;
  lua_newtable(L);
  lua_pushcfunction(L, finalize);
  lua_setfield(L, -2, "__gc");
  lua_setmetatable(L, -2);
  lua_pop(L, 1);
  if (caller == DIRECT) run_allocations(L, &p);
  else assert(lua_cpcall(L, call_allocations, &p) == 0);
  if (p.target) assert(strcmp(lua_tostring(p.target, 1), "retained") == 0);
  lua_close(L);
  assert(p.finalized == 1);
}

int main(void)
{
  int k, c;
  for (k = 0; k < KIND_COUNT; k++)
    for (c = DIRECT; c <= SUSPENDED; c++)
      check((enum Constructor)k, (enum Caller)c);
  puts("t-api-allocation-gc OK");
  return 0;
}
