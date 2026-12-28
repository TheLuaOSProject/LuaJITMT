/* Errors while returning debug information from a local or suspended state. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "lj_err.h"
#include "lj_tab.h"
#include "lj_thr.h"
#include "lj_tg.h"

static lua_State *target;
static int input, failure, runtime_error, fired, handled;
static const void *error_identity;
static const char chunk[] = "local v=42\ncoroutine.yield()\nreturn v";

static void fail_at(lua_State *L, int stage)
{
  if (failure == stage) {
    failure = 0;
    fired++;
    if (runtime_error) {
      lua_newtable(L);
      lua_pushinteger(L, 73);
      lua_rawseti(L, -2, 1);
      error_identity = lua_topointer(L, -1);
      lua_error(L);
    }
    lj_err_mem(L);
  }
}

void *__real_lj_mem_realloc(lua_State *L, void *p, GCSize osz, GCSize nsz);
void *__wrap_lj_mem_realloc(lua_State *L, void *p, GCSize osz, GCSize nsz)
{
  if (failure == 3 && L == target && p == tvref(L->stack) && nsz > osz)
    fail_at(L, 3);
  return __real_lj_mem_realloc(L, p, osz, nsz);
}

GCtab *__real_lj_tab_new(lua_State *L, uint32_t asize, uint32_t hbits);
GCtab *__wrap_lj_tab_new(lua_State *L, uint32_t asize, uint32_t hbits)
{
  fail_at(L, 1);
  return __real_lj_tab_new(L, asize, hbits);
}

TValue *__real_lj_tab_setint(lua_State *L, GCtab *t, int32_t key);
TValue *__wrap_lj_tab_setint(lua_State *L, GCtab *t, int32_t key)
{
  fail_at(L, 2);
  return __real_lj_tab_setint(L, t, key);
}

static int request_lines(lua_State *L)
{
  lua_Debug ar = {0};
  lua_State *T = target ? target : L;
  if (input) {
    if (!target) assert(luaL_loadstring(T, chunk) == 0);
  } else {
    assert(lua_getstack(T, 1, &ar));
  }
  failure = (int)lua_tointeger(L, 1);
  (void)lua_getinfo(T, input ? ">fL" : "fL", &ar);
  return 0;
}

enum Target { CURRENT_MAIN, SUSPENDED, CURRENT_COROUTINE };

static int handle_error(lua_State *L)
{
  assert(lua_istable(L, 1) && lua_topointer(L, 1) == error_identity);
  handled++;
  lua_gc(L, LUA_GCCOLLECT, 0);
  return 1;
}

static void check_error(enum Target mode, int by_function, int stage, int runtime)
{
  lua_State *L = luaL_newstate(), *caller;
  int errfunc = 0, status, top = 0;
  assert(L);
  luaL_openlibs(L);
  input = by_function;
  runtime_error = runtime;
  fired = handled = 0;
  target = NULL;
  if (mode == SUSPENDED) {
    target = lua_newthread(L);
    assert(luaL_loadstring(target, chunk) == 0);
    assert(lua_resume(target, 0) == LUA_YIELD);
    target->tg_hint = L2TG(L);  /* An ownerless callback state may have a hint. */
    lua_pushliteral(target, "saved stack");
    if (input) assert(luaL_loadstring(target, chunk) == 0);
    top = lua_gettop(target);
  }
  lua_pushcfunction(L, request_lines);
  lua_setglobal(L, "request_lines");
  caller = mode == CURRENT_COROUTINE ? lua_newthread(L) : L;
  if (runtime && mode != CURRENT_COROUTINE) {
    lua_pushcfunction(caller, handle_error);
    errfunc = lua_gettop(caller);
  }
  assert(luaL_loadstring(caller, "local k=19\nrequest_lines(...)\nreturn k") == 0);
  lua_pushinteger(caller, stage);
  status = mode == CURRENT_COROUTINE ? lua_resume(caller, 1) :
                                       lua_pcall(caller, 1, 1, errfunc);
  assert(fired == 1 && status == (runtime ? LUA_ERRRUN : LUA_ERRMEM));
  assert(handled == (errfunc != 0));
  if (runtime) {
    lua_gc(L, LUA_GCCOLLECT, 0);
    assert(lua_istable(caller, -1) && lua_topointer(caller, -1) == error_identity);
    lua_rawgeti(caller, -1, 1);
    assert(lua_tointeger(caller, -1) == 73);
    lua_pop(caller, 1);
  } else {
    assert(lua_type(caller, -1) == LUA_TSTRING);
    assert(strcmp(lua_tostring(caller, -1), "not enough memory") == 0);
  }
  assert(lj_tg_cur_L(G(L)) == L);
  if (mode == CURRENT_COROUTINE)
    assert(lua_status(caller) == status && lj_state_owner_acq(caller) == 0);
  if (mode == SUSPENDED) {
    assert(lj_state_owner_acq(target) == 0 && lua_status(target) == LUA_YIELD);
    assert(target->tg_hint == L2TG(L) && lua_gettop(target) == top);
    if (input) {
      assert(lua_isfunction(target, -1));
      lua_pop(target, 1);
    }
    assert(strcmp(lua_tostring(target, -1), "saved stack") == 0);
    lua_pop(target, 1);
    assert(lua_resume(target, 0) == 0 && lua_tointeger(target, -1) == 42);
  }
  lua_close(L);
}

static int request_local(lua_State *L)
{
  lua_Debug ar = {0};
  (void)L;
  assert(lua_getstack(target, 1, &ar));
  failure = 3;
  (void)lua_getlocal(target, &ar, 1);
  return 0;
}

static void check_local_growth_failure(void)
{
  lua_State *L = luaL_newstate();
  int top;
  assert(L);
  luaL_openlibs(L);
  target = lua_newthread(L);
  assert(luaL_loadstring(target, chunk) == 0);
  assert(lua_resume(target, 0) == LUA_YIELD);
  while (target->top < tvref(target->maxstack)-1)
    lua_pushnil(target);
  top = lua_gettop(target);
  runtime_error = fired = 0;
  lua_pushcfunction(L, request_local);
  assert(lua_pcall(L, 0, 0, 0) == LUA_ERRMEM && fired == 1);
  assert(lj_tg_cur_L(G(L)) == L && target->tg_hint == NULL);
  assert(lj_state_owner_acq(target) == 0 && lua_status(target) == LUA_YIELD);
  assert(lua_gettop(target) == top);
  lua_settop(target, 0);
  assert(lua_resume(target, 0) == 0 && lua_tointeger(target, -1) == 42);
  lua_close(L);
}

int main(void)
{
  int mode, by_function, stage, runtime;
  for (mode = CURRENT_MAIN; mode <= CURRENT_COROUTINE; mode++)
    for (by_function = 0; by_function <= 1; by_function++)
      for (stage = 1; stage <= 2; stage++)
        for (runtime = 0; runtime <= 1; runtime++)
          check_error((enum Target)mode, by_function, stage, runtime);
  check_local_growth_failure();
  puts("t-debug-getinfo-error OK");
  return 0;
}
