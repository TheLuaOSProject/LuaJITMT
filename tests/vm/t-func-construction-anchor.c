/*
** Focused regression test for Lua-function construction anchors and OOM
** cancellation. Built with LJ_FUNC_TEST_HELPERS enabled.
*/

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include "lj_obj.h"
#include "lj_frame.h"
#include "lj_func.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "../lib/gc2_pacing_helpers.h"
#include "lj_state.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "lj_vm.h"

#include "../lib/lua_fixture_helpers.h"
#include "../lib/thread_fixture_helpers.h"

enum {
  CAPTURE_THREADS = 4,
  CAPTURE_ITERS = 1200
};

typedef struct ConstructCtx {
  GCproto *pt;
  GCtab *env;
  GCfunc *fn;
  uint32_t anchoridx;
} ConstructCtx;

typedef struct InheritCtx {
  GCproto *pt;
  GCfuncL *parent;
  GCfunc *fn;
  ptrdiff_t baseofs;
} InheritCtx;

typedef struct CaptureThreadCtx {
  lua_State *L;
  GCproto *pt;
  GCfuncL *parent;
  ljt_barrier_t *start;
  BCReg maxslot;
  int status;
} CaptureThreadCtx;

static GCproto *first_child_proto(GCproto *pt)
{
  MSize i, n = proto_sizekgc_acq(pt);
  for (i = 0; i < n; i++) {
    GCobj *o = proto_kgc(pt, -(int32_t)i - 1);
    if (o && o->gch.gct == ~LJ_TPROTO)
      return gco2pt(o);
  }
  return NULL;
}

static TValue *construct_empty_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  ConstructCtx *ctx = (ConstructCtx *)ud;
  UNUSED(dummy);
  cframe_errfunc(L->cframe) = -1;
  ctx->fn = lj_func_newL_empty(L, ctx->pt, ctx->env, ctx->anchoridx);
  return NULL;
}

static TValue *construct_inherit_cp(lua_State *L, lua_CFunction dummy,
				    void *ud)
{
  InheritCtx *ctx = (InheritCtx *)ud;
  UNUSED(dummy);
  cframe_errfunc(L->cframe) = -1;
  ctx->fn = lj_func_newL_gc_forjit(L, restorestack(L, ctx->baseofs),
                                 ctx->pt, ctx->parent);
  return NULL;
}

static void test_each_upvalue_oom(lua_State *L)
{
  TGState *tg = L2TG(L);
  GCfunc *outer;
  GCproto *child;
  uint32_t nth;

  ljt_lua_dostring(L,
    "return function()\n"
    "  local a, b, c = 1, 2, 3\n"
    "  return function() return a + b + c end\n"
    "end\n");
  outer = funcV(L->top-1);
  child = first_child_proto(funcproto(outer));
  assert(child != NULL && child->sizeuv == 3);

  for (nth = 1; nth <= child->sizeuv; nth++) {
    ConstructCtx ctx;
    TValue ptv;
    TValue *anchor;
    uint32_t anchor_base = lj_tg_root_anchor_top_acq(tg);
    uint64_t total;
    int stacktop = lua_gettop(L);
    int errcode;

    setprotoV(L, &ptv, child);
    anchor = lj_tg_root_anchor_push(L, tg, &ptv, &ctx.anchoridx);
    assert(anchor != NULL && ctx.anchoridx == anchor_base);
    lj_gc_pubroot(L, anchor);
    ctx.pt = child;
    ctx.env = lj_state_env_acq(L);
    ctx.fn = NULL;
    total = lj_gc_total_load(G(L));

    lj_func_test_fail_empty_uv_after(nth);
    errcode = lj_vm_cpcall(L, NULL, &ctx, construct_empty_cp);
    assert(errcode == LUA_ERRMEM);
    assert(ctx.fn == NULL);
    assert(lj_func_test_empty_uv_fail_remaining() == 0);
    assert(lj_tg_root_anchor_top_acq(tg) == anchor_base + 1u);
    anchor = lj_tg_root_anchor_slot_acq(tg, ctx.anchoridx);
    assert(anchor != NULL && tvisproto(anchor) && protoV(anchor) == child);
    assert(lj_gc_total_load(G(L)) == total);

    lj_tg_root_anchor_pop(tg, ctx.anchoridx);
    assert(lj_tg_root_anchor_top_acq(tg) == anchor_base);
    lua_settop(L, stacktop);
  }
}

static void test_capture_oom(lua_State *L)
{
  TGState *tg = L2TG(L);
  InheritCtx ctx;
  GCfunc *parent;
  GCproto *child;
  TValue *base;
  uint32_t anchors;
  MSize i, nth;
  BCReg maxslot = 0;
  int top;

  lua_settop(L, 0);
  ljt_lua_dostring(L,
    "return function()\n"
    "  local a, b = 10, 20\n"
    "  return function() return a + b end\n"
    "end\n");
  parent = funcV(L->top-1);
  child = first_child_proto(funcproto(parent));
  assert(child && child->sizeuv == 2 && proto_celluv(child));
  for (i = 0; i < child->sizeuv; i++) {
    uint32_t v = proto_uv(child)[i];
    assert(v & PROTO_UV_LOCAL);
    if ((BCReg)(v & 0xffu) > maxslot)
      maxslot = (BCReg)(v & 0xffu);
  }

  assert(lua_checkstack(L, (int)maxslot + 4));
  base = L->top;
  ctx.baseofs = savestack(L, base);
  for (i = 0; i <= maxslot; i++) {
    setintV(L->top, (int32_t)i + 1);
    lj_state_stack_pubtv(L, L, L->top);
    L->top++;
  }
  ctx.pt = child;
  ctx.parent = &parent->l;
  ctx.fn = NULL;
  top = lua_gettop(L);
  anchors = lj_tg_root_anchor_top_acq(tg);
  for (nth = 1; nth <= child->sizeuv; nth++) {
    uint64_t total = lj_gc_total_load(G(L));
    lj_func_test_fail_capture_after(nth);
    assert(lj_vm_cpcall(L, NULL, &ctx, construct_inherit_cp) == LUA_ERRMEM);
    assert(ctx.fn == NULL && lj_func_test_capture_fail_remaining() == 0);
    assert(lj_tg_root_anchor_top_acq(tg) == anchors);
    assert(lj_gc_total_load(G(L)) == total);
    base = restorestack(L, ctx.baseofs);
    /* A partially allocated closure must leave every source slot raw. */
    for (i = 0; i <= maxslot; i++)
      assert(tvisnumber(base + i) && numberVnum(base + i) == (lua_Number)i + 1);
    lua_settop(L, top);
  }

  assert(lj_vm_cpcall(L, NULL, &ctx, construct_inherit_cp) == LUA_OK);
  assert(ctx.fn != NULL && lj_tg_root_anchor_top_acq(tg) == anchors);
  base = restorestack(L, ctx.baseofs);
  for (i = 0; i < child->sizeuv; i++) {
    GCupval *uv = func_uv_acq(&ctx.fn->l, (uint32_t)i);
    TValue *slot = base + (proto_uv(child)[i] & 0xffu);
    assert(uv->closed && uvval(uv) == &uv->tv);
    assert(itype(slot) == LJ_TUPVAL && gcV(slot) == obj2gco(uv));
  }
  lua_settop(L, 0);
  (void)lua_gc(L, LUA_GCCOLLECT, 0);
}

static void *capture_thread_main(void *ud)
{
  CaptureThreadCtx *ctx = (CaptureThreadCtx *)ud;
  lua_State *L = ctx->L;
  int iter;
  if (!lj_threading_attach(L)) {
    ctx->status = 1;
    (void)ljt_barrier_wait(ctx->start);
    return NULL;
  }
  if (!lua_checkstack(L, (int)ctx->maxslot + 4)) {
    ctx->status = 2;
    (void)ljt_barrier_wait(ctx->start);
    lj_threading_detach(L, 1);
    return NULL;
  }
  lua_settop(L, 0);
  {
    int br = ljt_barrier_wait(ctx->start);
    if (br != 0 && br != LJT_BARRIER_SERIAL_THREAD) {
      ctx->status = 3;
      lj_threading_detach(L, 1);
      return NULL;
    }
  }
  for (iter = 0; iter < CAPTURE_ITERS; iter++) {
    MSize i;
    GCfunc *fn;
    TValue fnv;
    for (i = 0; i <= ctx->maxslot; i++) {
      setintV(L->base + i, iter + (int32_t)i);
      lj_state_stack_pubtv(L, L, L->base + i);
    }
    L->top = L->base + ctx->maxslot + 1;
    fn = lj_func_newL_gc_forjit(L, L->base, ctx->pt, ctx->parent);
    setfuncV(L, &fnv, fn);
    copyTVrel(L, L->top, &fnv);
    lj_state_stack_pubtv(L, L, L->top);
    L->top++;
    assert(fn != NULL && lj_funcL_nupvalues(&fn->l) == ctx->pt->sizeuv);
    for (i = 0; i < ctx->pt->sizeuv; i++) {
      uint32_t slot = proto_uv(ctx->pt)[i] & 0xffu;
      GCupval *uv = func_uv_acq(&fn->l, (uint32_t)i);
      assert(uv->closed && uvval(uv) == &uv->tv);
      assert(gcV(L->base + slot) == obj2gco(uv));
      assert(numberVnum(uvval(uv)) == (lua_Number)iter + slot);
    }
    L->top = L->base;
  }
  ctx->status = 0;
  lj_threading_detach(L, 1);
  return NULL;
}

static void test_concurrent_per_state_captures(lua_State *L)
{
  global_State *g = G(L);
  pthread_t thread[CAPTURE_THREADS];
  CaptureThreadCtx ctx[CAPTURE_THREADS];
  int ref[CAPTURE_THREADS];
  ljt_barrier_t start;
  GCfunc *parent;
  GCproto *child;
  uint64_t oldthreshold, oldhard;
  BCReg maxslot = 0;
  MSize i;

  lua_settop(L, 0);
  ljt_lua_dostring(L,
    "return function()\n"
    "  local a, b = 1, 2\n"
    "  return function() return a + b end\n"
    "end\n");
  parent = funcV(L->top-1);
  child = first_child_proto(funcproto(parent));
  assert(child != NULL && child->sizeuv == 2);
  assert(proto_celluv(child));
  for (i = 0; i < child->sizeuv; i++) {
    uint32_t v = proto_uv(child)[i];
    assert(v & PROTO_UV_LOCAL);
    if ((BCReg)(v & 0xffu) > maxslot)
      maxslot = (BCReg)(v & 0xffu);
  }
  oldthreshold = lj_gc_threshold_load(g);
  oldhard = lj_gc2_hard_load(g);
  lj_gc_threshold_store(g, UINT64_MAX / 2u);
  ljt_gc2_set_hard(g, UINT32_MAX);
  assert(ljt_barrier_init(&start, CAPTURE_THREADS) == 0);
  for (i = 0; i < CAPTURE_THREADS; i++) {
    ctx[i].L = lua_newthread(L);
    ref[i] = luaL_ref(L, LUA_REGISTRYINDEX);
    ctx[i].pt = child;
    ctx[i].parent = &parent->l;
    ctx[i].start = &start;
    ctx[i].maxslot = maxslot;
    ctx[i].status = -1;
    assert(pthread_create(&thread[i], NULL, capture_thread_main, &ctx[i]) == 0);
  }
  for (i = 0; i < CAPTURE_THREADS; i++) {
    assert(pthread_join(thread[i], NULL) == 0);
    assert(ctx[i].status == 0);
    luaL_unref(L, LUA_REGISTRYINDEX, ref[i]);
  }
  assert(ljt_barrier_destroy(&start) == 0);
  lj_gc_threshold_store(g, oldthreshold);
  ljt_gc2_set_hard(g, oldhard);
  lua_settop(L, 0);
  (void)lua_gc(L, LUA_GCCOLLECT, 0);
}

int main(void)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  test_each_upvalue_oom(L);
  test_capture_oom(L);
  test_concurrent_per_state_captures(L);
  lua_close(L);
  puts("t-func-construction-anchor OK");
  return 0;
}
