#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"
#include "lj_arch.h"

#if LJ_PROFILE_SIGPROF
#include <signal.h>
#endif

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

#if LJ_PROFILE_SIGPROF
typedef struct CallbackError {
  Allocator *allocator;
  lua_State *control;
  const char *format;
  int replace, failed_calls, later_samples;
} CallbackError;

static int poke(lua_State *L)
{
  (void)L;
  assert(raise(SIGPROF) == 0);
  return 0;
}

static void later(void *ud, lua_State *L, int n, int vmstate)
{
  CallbackError *ctx = (CallbackError *)ud;
  (void)L; (void)vmstate;
  ctx->later_samples += n;
}

static void refuse_dump(void *ud, lua_State *L, int n, int vmstate)
{
  CallbackError *ctx = (CallbackError *)ud;
  size_t len;
  (void)n; (void)vmstate;
  ++ctx->failed_calls;
  if (ctx->replace) {
    luaJIT_profile_stop(ctx->control);
    luaJIT_profile_start(ctx->control, "i1000000", later, ctx);
  }
  assert(luaL_loadstring(ctx->control, "return") == 0);
  assert(lua_pcall(ctx->control, 0, 0, 0) == 0);
  ctx->allocator->refuse_large = 1;
  (void)luaJIT_profile_dumpstack(L, ctx->format, 1, &len);
  abort();  /* The large allocation was refused. */
}

static void check_callback_error(int replace, const char *format)
{
  Allocator a = {0};
  lua_State *L = new_vm(&a);
  CallbackError ctx = {&a, lua_newthread(L), format, replace, 0, 0};
  const char *drive = "poke(); local n=0; for i=1,128 do n=n+i end; return n";
  lua_register(L, "poke", poke);
  assert(luaL_loadstring(L, drive) == 0);
  luaJIT_profile_start(L, "i1000000", refuse_dump, &ctx);
  assert(lua_pcall(L, 0, 1, 0) == LUA_ERRMEM);
  a.refuse_large = 0;
  assert(ctx.failed_calls == 1 && lua_gettop(L) == 2);
  assert(strcmp(lua_tostring(L, -1), "not enough memory") == 0);
  assert(lua_gettop(ctx.control) == 0);
  lua_pop(L, 1);
  if (!replace) {
    luaJIT_profile_stop(L);
    luaJIT_profile_start(L, "i1000000", later, &ctx);
  }
  assert(luaL_dostring(L, drive) == 0);
  assert(lua_tointeger(L, -1) == 8256 && ctx.later_samples == 1);
  luaJIT_profile_stop(L);
  lua_close(L);
  assert(a.live == 0);
}

static int publish(lua_State *L)
{
  lua_pushthread(L);
  lua_setglobal(L, "profile_target");
  return 0;
}

static void inspect_busy(void *ud, lua_State *L, int n, int vmstate)
{
  size_t len;
  (void)L; (void)n; (void)vmstate;
  (void)luaJIT_profile_dumpstack((lua_State *)ud, "f", 1, &len);
  abort();  /* The worker still owns its coroutine. */
}

static void check_error_handler(void)
{
  lua_State *L = luaL_newstate();
  lua_State *worker;
  assert(L);
  luaL_openlibs(L);
  lua_register(L, "poke", poke);
  lua_register(L, "publish", publish);
  assert(luaL_dostring(L,
    "local th=require('threading'); local ready=th.channel(1); go=th.channel(1); "
    "w=th.spawn(function(ready, go) publish(); ready:send(true,10); "
    "assert(go:recv(10)); return true end,ready,go); assert(ready:recv(10))") == 0);
  lua_getglobal(L, "profile_target");
  worker = lua_tothread(L, -1);
  assert(worker && worker != L);
  luaJIT_profile_start(L, "i1000000", inspect_busy, worker);
  assert(luaL_dostring(L,
    "local ok,e=xpcall(function() poke(); local n=0; for i=1,128 do n=n+i end end, "
    "function(e) assert(e:find('thread busy')); return 'handled' end); "
    "assert(not ok and e=='handled')") == 0);
  luaJIT_profile_stop(L);
  assert(luaL_dostring(L, "go:send(true,10); assert(w:join(10))") == 0);
  lua_close(L);
}
#endif

int main(void)
{
  char *format = (char *)malloc(WIDTH + 1);
  assert(format);
  memset(format, 'A', WIDTH);
  format[WIDTH] = 0;
  check(0, format);
  check(1, format);
#if LJ_PROFILE_SIGPROF
  check_callback_error(0, format);
  check_callback_error(1, format);
  check_error_handler();
#endif
  free(format);
  puts("t-profile-stackdump OK");
  return 0;
}
