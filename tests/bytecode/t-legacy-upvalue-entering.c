/* Source and original v2 closures can be shared on the first admission. */

#include <assert.h>
#include <pthread.h>
#include <stdio.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

#include "lj_obj.h"
#include "lj_safepoint.h"
#include "lj_thr.h"

#include "../lib/lua_fixture_helpers.h"

typedef struct AttachCtx {
  lua_State *L;
  int attached;
} AttachCtx;

static void *attach_worker(void *arg)
{
  AttachCtx *ctx = (AttachCtx *)arg;
  ctx->attached = lj_threading_attach(ctx->L);
  if (ctx->attached)
    lj_threading_detach(ctx->L, 1);
  return NULL;
}

static int attach_with_live_captures(lua_State *L)
{
  global_State *g = G(L);
  GCfunc *first = funcV(L->base);
  GCfunc *second = funcV(L->base + 1);
  GCupval *uv = func_uv_acq(&first->l, 0);
  AttachCtx ctx;
  pthread_t worker;

  assert(uv == func_uv_acq(&second->l, 0));
  assert(uv->closed && uvval(uv) == &uv->tv);
  assert(mt_active_acq(g) == 0);
  ctx.L = lua_newthread(L);
  ctx.attached = 0;
  lj_native_enter(L2TG(L));
  assert(pthread_create(&worker, NULL, attach_worker, &ctx) == 0);
  assert(pthread_join(worker, NULL) == 0);
  (void)lj_native_leave(L);
  assert(ctx.attached && mt_active_acq(g) == 1);
  assert(mt_live_acq(g) == 0 && mt_entering_acq(g) == 0);
  return 0;
}

static void check_source_activation(int jit_on)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  if (!jit_on)
    (void)luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);
  lua_pushcfunction(L, attach_with_live_captures);
  lua_setglobal(L, "attach_with_live_captures");
  ljt_lua_dostring(L,
    "local x = 10\n"
    "local function read() return x end\n"
    "local function write(n) x = n end\n"
    "assert(debug.upvalueid(read, 1) == debug.upvalueid(write, 1))\n"
    "attach_with_live_captures(read, write)\n"
    "local task = require('threading').spawn(function()\n"
    "  write(22)\n"
    "  collectgarbage('collect')\n"
    "  return read()\n"
    "end)\n"
    "local ok, value = task:join()\n"
    "assert(ok and value == 22 and x == 22)\n"
    "x = 33\n"
    "assert(read() == 33)\n");
  lua_close(L);
}

static void check_stock_activation(const char *directory, const char *name,
                                   int jit_on)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  char path[1024];
  int n = snprintf(path, sizeof(path), "%s/%s", directory, name);
  assert(n > 0 && (size_t)n < sizeof(path));
  assert(mt_active_acq(G(L)) == 0);
  if (!jit_on)
    (void)luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);
  ljt_lua_assert_ok(L, luaL_loadfile(L, path), "load stock v2 sharing fixture");
  ljt_lua_pcall(L, 0, 1, "share a stock v2 closure on first admission");
  assert(lua_toboolean(L, -1));
  assert(mt_active_acq(G(L)) == 1);
  lua_close(L);
}

int main(int argc, char **argv)
{
  const char *dir = argc > 1 ? argv[1] : "tests/fixtures";
  int jit_on;
  for (jit_on = 0; jit_on <= 1; jit_on++) {
    check_source_activation(jit_on);
    check_stock_activation(dir, "legacy-bytecode-sharing-stripped.bc", jit_on);
    check_stock_activation(dir, "legacy-bytecode-sharing-stripped-be.bc", jit_on);
  }
  puts("t-legacy-upvalue-entering OK: source and stock v2 captures share cells at first admission");
  return 0;
}
