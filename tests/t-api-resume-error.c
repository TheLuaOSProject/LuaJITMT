/* Preserve coroutine status, stack and caller error handling across the C API. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lj_err.h"
#include "lj_str.h"
#include "lj_thr.h"
#include "lualib.h"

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

typedef enum MetaOp {
  GET_FIELD, SET_FIELD, CONCAT, GET_TABLE, SET_TABLE, EQUAL, LESS, CALL_META,
  INVALID_GET
} MetaOp;

static lua_State *target;
static MetaOp metaop;
static int handler_calls;

static int caller_handler(lua_State *L)
{
  assert(lj_state_owner_acq(target) == 0 && lua_status(target) == LUA_YIELD);
  assert(lua_gettop(L) == 1);
  if (metaop == INVALID_GET) {
    assert(lua_type(L, 1) == LUA_TSTRING && strstr(lua_tostring(L, 1), "index"));
  } else {
    lua_getglobal(L, "error_object");
    assert(lua_rawequal(L, -1, 1));
  }
  handler_calls++;
  lua_pushliteral(L, "handled once");
  return 1;
}

static int meta_api(lua_State *L)
{
  switch (metaop) {
  case GET_FIELD: lua_getfield(target, -2, "missing"); break;
  case SET_FIELD: lua_setfield(target, -2, "missing"); break;
  case CONCAT: lua_concat(target, 3); break;
  case GET_TABLE: lua_gettable(target, -2); break;
  case SET_TABLE: lua_settable(target, -3); break;
  case EQUAL: lua_pushboolean(L, lua_equal(target, -1, -2)); return 1;
  case LESS: lua_pushboolean(L, lua_lessthan(target, -2, -1)); return 1;
  case CALL_META: assert(luaL_callmeta(target, 2, "__call")); break;
  case INVALID_GET: lua_getfield(target, 1, "cannot_index_number"); break;
  }
  return 0;
}

static void check_suspended_meta(lua_State *L, MetaOp op, int fail)
{
  static const char program[] =
    "local tail, fail = ...\n"
    "local function f()\n"
    "  if fail then error(error_object, 0) end\n"
    "  assert(not pcall(error, 'caught inside metamethod'))\n"
    "  return 43\n"
    "end\n"
    "local mt = {__index=f, __newindex=f, __concat=f, __eq=f, __lt=f, __call=f}\n"
    "local t = setmetatable({}, mt)\n"
    "if tail == 'key' then return coroutine.yield(73, t, 'k') end\n"
    "if tail == 'pair' then return coroutine.yield(73, t, 'k', 41) end\n"
    "if tail == 'cat' then return coroutine.yield(73, t, 41, 'x') end\n"
    "if tail == 'obj' then return coroutine.yield(73, t, setmetatable({}, mt)) end\n"
    "return coroutine.yield(73, t, 41)";
  int status, input_top, output_top;
  const void *obj, *other = NULL;
  lua_settop(L, 0);
  target = lua_newthread(L);
  assert(luaL_loadstring(target, program) == 0);
  lua_pushstring(target, op == GET_TABLE ? "key" : op == SET_TABLE ? "pair" :
                 op == CONCAT ? "cat" : op == EQUAL || op == LESS ? "obj" : "");
  lua_pushboolean(target, fail);
  assert(lua_resume(target, 2) == LUA_YIELD);
  input_top = lua_gettop(target);
  obj = lua_topointer(target, 2);
  assert(obj);
  if (op == EQUAL || op == LESS) {
    other = lua_topointer(target, 3);
    assert(other && other != obj);
  }
  metaop = op;
  handler_calls = 0;
  lua_pushcfunction(L, caller_handler);
  lua_pushcfunction(L, meta_api);
  status = lua_pcall(L, 0, LUA_MULTRET, 2);
  assert(lj_state_owner_acq(target) == 0 && lua_status(target) == LUA_YIELD);
  assert(lua_tointeger(target, 1) == 73);
  if (fail) {
    assert(status == LUA_ERRRUN && handler_calls == 1 && lua_gettop(L) == 3);
    check_message(L, "handled once");
    assert(lua_gettop(target) == input_top && lua_topointer(target, 2) == obj);
    if (op == GET_TABLE || op == SET_TABLE)
      assert(strcmp(lua_tostring(target, 3), "k") == 0);
    else if (other)
      assert(lua_topointer(target, 3) == other);
    else
      assert(lua_tointeger(target, 3) == 41);
    if (op == CONCAT) assert(strcmp(lua_tostring(target, 4), "x") == 0);
    if (op == SET_TABLE) assert(lua_tointeger(target, 4) == 41);
  } else {
    assert(status == 0 && handler_calls == 0);
    output_top = op == GET_FIELD || op == CALL_META ? 4 :
                 op == SET_TABLE || op == SET_FIELD || op == CONCAT ? 2 : 3;
    assert(lua_gettop(target) == output_top);
    if (op != CONCAT) assert(lua_topointer(target, 2) == obj);
    if (other) {
      assert(lua_topointer(target, 3) == other);
      assert(lua_gettop(L) == 3 && lua_toboolean(L, 3));
    } else {
      assert(lua_gettop(L) == 2);
      if (op != SET_FIELD && op != SET_TABLE)
        assert(lua_tointeger(target, -1) == 43);
    }
  }
  lua_settop(target, 0);
  lua_pushinteger(target, 91);
  assert(lua_resume(target, 1) == 0);
  assert(lua_gettop(target) == 1 && lua_tointeger(target, 1) == 91);
  assert(lj_state_owner_acq(target) == 0);
}

int main(void)
{
  lua_State *L = luaL_newstate(), *co;
  int op;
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
  luaL_openlibs(L);
  lua_newtable(L);
  lua_setglobal(L, "error_object");
  for (op = GET_FIELD; op <= CALL_META; op++) {
    check_suspended_meta(L, (MetaOp)op, 0);
    check_suspended_meta(L, (MetaOp)op, 1);
  }
  check_suspended_meta(L, INVALID_GET, 1);
  lua_close(L);
  puts("t-api-resume-error OK");
  return 0;
}
