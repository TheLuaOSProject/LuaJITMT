#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

enum { WIDTH = 1024 * 1024 + 1 };

typedef struct Allocator {
  size_t live;
  int refuse_large;
} Allocator;

typedef struct Dump {
  lua_State *target;
  const char *format;
  const char *bytes;
  size_t length;
} Dump;

static void *allocate(void *ud, void *ptr, size_t old, size_t size)
{
  Allocator *a = (Allocator *)ud;
  void *p;
  if (a->refuse_large && size >= WIDTH && size > old)
    return NULL;
  assert(a->live >= old);
  if (!size) {
    free(ptr);
    a->live -= old;
    return NULL;
  }
  p = realloc(ptr, size);
  if (p) a->live = a->live - old + size;
  return p;
}

static int dump(lua_State *L)
{
  Dump *d = (Dump *)lua_touserdata(L, 1);
  int top = lua_gettop(L);
  d->bytes = luaJIT_profile_dumpstack(d->target ? d->target : L, d->format,
                                      1, &d->length);
  assert(lua_gettop(L) == top);
  return 0;
}

static int call_dump(lua_State *L, Dump *d)
{
  lua_pushcfunction(L, dump);
  lua_pushlightuserdata(L, d);
  return lua_pcall(L, 1, 0, 0);
}

static void sample(void *ud, lua_State *L, int n, int state)
{
  (void)ud; (void)L; (void)n; (void)state;
}

static lua_State *new_vm(Allocator *a)
{
  lua_State *L = lua_newstate(allocate, a);
  assert(L);
  luaL_openlibs(L);
  return L;
}

static void check(int active, char *format)
{
  Allocator a = {0}, b = {0};
  lua_State *L = new_vm(&a), *other = new_vm(&b);
  lua_State *co = lua_newthread(L);
  Dump d = {co, format, NULL, 0}, short_dump = {NULL, "B", NULL, 0};
  int held;
  assert(luaL_loadstring(co, "coroutine.yield(); return 27") == 0);
  assert(lua_resume(co, 0) == LUA_YIELD);
  if (active) luaJIT_profile_start(L, "i1000000", sample, NULL);

  a.refuse_large = 1;
  assert(call_dump(L, &d) == LUA_ERRMEM);
  lua_pop(L, 1);
  a.refuse_large = 0;
  assert(call_dump(L, &d) == 0 && d.length == WIDTH);
  assert(memcmp(d.bytes, format, WIDTH) == 0);
  assert(lua_resume(co, 0) == 0 && lua_tointeger(co, -1) == 27);
  assert(call_dump(other, &short_dump) == 0 && short_dump.length == 1);
  assert(short_dump.bytes[0] == 'B');
  lua_close(other);
  assert(b.live == 0);
  lua_gc(L, LUA_GCCOLLECT, 0);
  assert(memcmp(d.bytes, format, WIDTH) == 0);
  if (active) {
    held = lua_gc(L, LUA_GCCOUNT, 0);
    luaJIT_profile_stop(L);
    assert(held - lua_gc(L, LUA_GCCOUNT, 0) >= WIDTH / 1024);
  }
  lua_close(L);
  assert(a.live == 0);
}

int main(void)
{
  char *format = (char *)malloc(WIDTH + 1);
  assert(format);
  memset(format, 'A', WIDTH);
  format[WIDTH] = 0;
  check(0, format);
  check(1, format);
  free(format);
  puts("t-profile-stackdump OK");
  return 0;
}
