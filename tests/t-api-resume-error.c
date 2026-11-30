/* Preserve the Lua error value when rejecting a non-suspended coroutine. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lj_err.h"
#include "lj_str.h"

static const char invalid_resume[] = "cannot resume non-suspended coroutine";
static int refuse_message;

GCstr *__real_lj_str_new(lua_State *L, const char *str, size_t len);
GCstr *__wrap_lj_str_new(lua_State *L, const char *str, size_t len)
{
  if (refuse_message && len == sizeof(invalid_resume)-1 &&
      memcmp(str, invalid_resume, len) == 0) {
    refuse_message = 0;
    lj_err_mem(L);
  }
  return __real_lj_str_new(L, str, len);
}

static int resume_self(lua_State *L)
{
  assert(lua_resume(L, 0) == LUA_ERRRUN);
  return 1;
}

static int fail_coroutine(lua_State *L)
{
  lua_pushliteral(L, "initial error");
  return lua_error(L);
}

static void check_message(lua_State *L, const char *msg)
{
  assert(lua_type(L, -1) == LUA_TSTRING);
  assert(strcmp(lua_tostring(L, -1), msg) == 0);
}

int main(void)
{
  lua_State *L = luaL_newstate(), *co;
  assert(L);
  lua_pushcfunction(L, resume_self);
  lua_pushinteger(L, 293);
  refuse_message = 1;
  assert(lua_pcall(L, 1, 1, 0) == LUA_ERRMEM);
  assert(!refuse_message);
  check_message(L, "not enough memory");
  lua_pop(L, 1);
  lua_pushcfunction(L, resume_self);
  assert(lua_pcall(L, 0, 1, 0) == 0);
  check_message(L, invalid_resume);
  lua_pop(L, 1);

  co = lua_newthread(L);
  lua_pushcfunction(co, fail_coroutine);
  assert(lua_resume(co, 0) == LUA_ERRRUN);
  check_message(co, "initial error");
  refuse_message = 1;
  assert(lua_resume(co, 0) == LUA_ERRMEM);
  assert(!refuse_message);
  check_message(co, "not enough memory");
  assert(lua_status(co) == LUA_ERRRUN);
  assert(lua_resume(co, 0) == LUA_ERRRUN);
  check_message(co, invalid_resume);
  assert(lua_gettop(L) == 1 && lua_tothread(L, -1) == co);
  assert(luaL_dostring(L, "return 40+2") == 0);
  assert(lua_tointeger(L, -1) == 42);
  lua_close(L);
  puts("t-api-resume-error OK");
  return 0;
}
