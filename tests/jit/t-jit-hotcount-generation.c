/*
** Deterministic TG-local JIT hotcount reset-generation regression.
*/

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_dispatch.h"
#include "lj_gc2.h"
#include "lj_jit.h"
#include "lj_safepoint.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "../lib/lua_fixture_helpers.h"

#ifndef LJ_GC2_TEST_HELPERS
#error "t-jit-hotcount-generation requires LJ_GC2_TEST_HELPERS"
#endif

#define HOTCOUNT_TEST_GEN_SHIFT 16u
#define HOTCOUNT_TEST_VALUE_MASK UINT64_C(0xffff)
#define HOTCOUNT_TEST_WAIT 2000000u

typedef struct AttachResetCtx {
  global_State *g;
  TGState tg;
  uint32_t attached;
  uint32_t release;
  uint32_t done;
} AttachResetCtx;

static uint64_t desired_generation(global_State *g)
{
  return lj_tg_hotcount_reset_word_acq(g->main_tg) >>
    HOTCOUNT_TEST_GEN_SHIFT;
}

static HotCount desired_value(global_State *g)
{
  return (HotCount)(lj_tg_hotcount_reset_word_acq(g->main_tg) &
                    HOTCOUNT_TEST_VALUE_MASK);
}

static void assert_filled(TGState *tg, HotCount value, uint64_t generation)
{
  uint32_t i;
  assert(lj_tg_hotcount_applied_generation_acq(tg) == generation);
  for (i = 0; i < HOTCOUNT_SIZE; i++)
    assert(tg->hotcount[i] == value);
}

#if LJ_TARGET_X64
static int publish_during_loop(lua_State *L)
{
  global_State *g = G(L);
  jit_param_rel(G2J(g), JIT_P_hotloop, (int32_t)luaL_checkinteger(L, 1));
  assert(lj_dispatch_hotcount_publish(g) !=
         lj_tg_hotcount_applied_generation_acq(L2TG(L)));
  return 0;
}

static void test_lazy_loop_resets(lua_State *L)
{
  static const char *const loops[] = {
    "local n=0; for i=1,3 do if i==1 then publish(101) end; n=n+i end; return n",
    "local n=0; while n<6 do if n==0 then publish(102) end; n=n+2 end; return n",
    "local n=0; for _,v in pairs({1,2,3}) do "
    "if n==0 then publish(103) end; n=n+v end; return n",
    "local n=0; for _,v in ipairs({1,2,3}) do "
    "if n==0 then publish(104) end; n=n+v end; return n"
  };
  TGState *tg = L2TG(L);
  unsigned i, j;
  lua_register(L, "publish", publish_during_loop);
  for (i = 0; i < sizeof(loops)/sizeof(loops[0]); i++) {
    HotCount value = (HotCount)((101 + i) * HOTCOUNT_LOOP - 1);
    uint64_t generation = desired_generation(G(L));
    unsigned decrements = 0;
    ljt_lua_dostring(L, loops[i]);
    assert(lua_tointeger(L, -1) == 6);
    lua_pop(L, 1);
    assert(desired_generation(G(L)) == generation + 1);
    assert(lj_tg_hotcount_applied_generation_acq(tg) == generation + 1);
    for (j = 0; j < HOTCOUNT_SIZE; j++) {
      assert(tg->hotcount[j] <= value);
      decrements += value - tg->hotcount[j];
    }
    assert(decrements > 0 && decrements <= 8 * HOTCOUNT_LOOP);
  }
}
#endif

static void clear_stopreq(TGState *tg)
{
  (void)lj_tg_flags_and_rlx(
    tg, (uint8_t)~(TGF_STOPREQ|TGF_STOPREQ_FRESH));
  lj_tg_poll_rel(tg, 0);
  assert(lj_tg_reqmask_acq(tg) == 0);
}

static void wait_nonzero(uint32_t *value)
{
  uint32_t i;
  for (i = 0; la_load32_acq(value) == 0 && i < HOTCOUNT_TEST_WAIT; i++)
    (void)lj_thr_retry_yield(NULL);
  assert(la_load32_acq(value) != 0);
}

static void wait_attach_pause(void)
{
  uint32_t i;
  for (i = 0;
       lj_tg_test_hotcount_attach_paused() == 0 && i < HOTCOUNT_TEST_WAIT;
       i++)
    (void)lj_thr_retry_yield(NULL);
  assert(lj_tg_test_hotcount_attach_paused() != 0);
}

typedef struct ProtoFlagsPeer {
  lua_State *L;
  uint32_t ready, start, done;
} ProtoFlagsPeer;

static void *make_and_inspect_closures(void *arg)
{
  ProtoFlagsPeer *peer = (ProtoFlagsPeer *)arg;
  assert(lj_threading_attach(peer->L));
  la_store32_rel(&peer->ready, 1);
  while (!la_load32_acq(&peer->start))
    (void)lj_thr_retry_yield(peer->L);
  ljt_lua_pcall(peer->L, 0, 0, "inspect shared prototype");
  la_store32_rel(&peer->done, 1);
  lj_threading_detach(peer->L, 1);
  return NULL;
}

static void test_shared_proto_flags(void)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  ProtoFlagsPeer peer = {0};
  pthread_t thread;
  GCproto *pt;
  unsigned i;
  lua_gc(L, LUA_GCSTOP, 0);
  assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE|LUAJIT_MODE_OFF));
  ljt_lua_dostring(L,
    "local function factory()\n"
    "  return function(x, ...) return function() return x end end\n"
    "end\n"
    "local info = require('jit.util').funcinfo\n"
    "return factory(), function()\n"
    "  for i=1,64 do\n"
    "    local f = factory(); local p = info(f)\n"
    "    assert(p.isvararg and p.children and p.params == 1)\n"
    "    local u = debug.getinfo(f, 'u')\n"
    "    assert(u.isvararg and u.nparams == 1)\n"
    "    local copy = assert(loadstring(string.dump(f)))\n"
    "    assert(f(i)() == i and copy(i)() == i)\n"
    "  end\n"
    "end");
  pt = funcproto(funcV(L->base));
  peer.L = lua_newthread(L);
  lua_pushvalue(L, 2);
  lua_xmove(L, peer.L, 1);
  assert(pthread_create(&thread, NULL, make_and_inspect_closures, &peer) == 0);
  while (!la_load32_acq(&peer.ready))
    (void)lj_thr_retry_yield(L);
  la_store32_rel(&peer.start, 1);
  for (i = 0; i < 128 || !la_load32_acq(&peer.done); i++) {
    assert(luaJIT_setmode(L, 1, LUAJIT_MODE_FUNC|LUAJIT_MODE_ON));
    (void)lj_thr_retry_yield(L);
  }
  assert(pthread_join(thread, NULL) == 0);
  assert(luaJIT_setmode(L, 1, LUAJIT_MODE_FUNC|LUAJIT_MODE_OFF));
  assert(proto_flags_acq(pt) ==
         (uint8_t)(7u * PROTO_CLCOUNT | PROTO_VARARG | PROTO_CHILD));
  assert(proto_jit_disabled_acq(pt));
  lua_close(L);
}

static void *attach_reset_thread(void *arg)
{
  AttachResetCtx *ctx = (AttachResetCtx *)arg;
  lj_thr_set_tg(&ctx->tg);
  lj_tg_attach(ctx->g, &ctx->tg);
  la_store32_rel(&ctx->attached, 1);
  while (la_load32_acq(&ctx->release) == 0)
    (void)lj_thr_retry_yield(NULL);
  lj_tg_detach(ctx->g, &ctx->tg);
  la_store32_rel(&ctx->done, 1);
  return NULL;
}

static void test_attach_generation_window(global_State *g, jit_State *J)
{
  AttachResetCtx ctx;
  pthread_t thread;
  uint64_t before, published;
  HotCount value;

  ctx.g = g;
  ctx.attached = 0;
  ctx.release = 0;
  ctx.done = 0;
  lj_tg_init_thread(g, &ctx.tg, NULL, 0);
  lj_tg_tid_rel(&ctx.tg, lj_thr_newid());

  before = desired_generation(g);
  lj_tg_test_hotcount_attach_pause(1);
  assert(pthread_create(&thread, NULL, attach_reset_thread, &ctx) == 0);
  wait_attach_pause();

  /* The TG has completed its pre-list catch-up but is not reachable from the
  ** handshake's mandatory legacy list. Publish and complete a reset now. */
  jit_param_rel(J, JIT_P_hotloop, 23);
  published = lj_dispatch_hotcount_publish(g);
  assert(published == before + 1u);
  value = (HotCount)(23u * HOTCOUNT_LOOP - 1u);
  assert(lj_gc2_handshake(g, LJ_GC2_HS_RESET_HOTCOUNT) == 1u);

  lj_tg_test_hotcount_attach_pause(0);
  wait_nonzero(&ctx.attached);
  /* The post-list-CAS recheck, not the completed handshake above, must apply
  ** this generation to the newly visible TG. */
  assert_filled(&ctx.tg, value, published);
  assert(gc2_hs_pending_acq(g) == 0);

  la_store32_rel(&ctx.release, 1);
  wait_nonzero(&ctx.done);
  assert(pthread_join(thread, NULL) == 0);
  assert(lj_tg_reclaim_dead(g) == 1u);
  assert(lj_tg_fini_thread(g, &ctx.tg));
}

int main(void)
{
  lua_State *L = luaL_newstate();
  global_State *g;
  jit_State *J;
  TGState *main_tg;
  TGState peer;
  BCIns pc[HOTCOUNT_SIZE + 1u];
  const BCIns *pc0 = &pc[0];
  const BCIns *pc1 = &pc[HOTCOUNT_SIZE];
  uint32_t bucket0, bucket1, i;
  uint64_t generation, next;
  HotCount value;

  assert(L != NULL);
  luaL_openlibs(L);
  g = G(L);
  J = G2J(g);
  main_tg = L->tg_hint;
  assert(main_tg != NULL && main_tg == g->main_tg);

  generation = desired_generation(g);
  value = desired_value(g);
  assert(generation != 0);
  assert_filled(main_tg, value, generation);
  assert(gc2_hs_pending_acq(g) == 0);

  /* A full runtime reset may mutate only TG buckets. GG.hotcount is retained
  ** as layout/bootstrap storage and must stay untouched. */
  for (i = 0; i < HOTCOUNT_SIZE; i++)
    G2GG(g)->hotcount[i] = (HotCount)(0x7100u + i);
  jit_param_rel(J, JIT_P_hotloop, 7);
  lj_dispatch_init_hotcount(g);
  generation++;
  value = (HotCount)(7u * HOTCOUNT_LOOP - 1u);
  assert(desired_generation(g) == generation);
  assert_filled(main_tg, value, generation);
  for (i = 0; i < HOTCOUNT_SIZE; i++)
    assert(G2GG(g)->hotcount[i] == (HotCount)(0x7100u + i));

  /* Two different PCs deliberately collide in the hashed table. The runtime
  ** retry helper must update exactly the current L's TG-local bucket. */
  bucket0 = (u32ptr(pc0) >> 2) & (HOTCOUNT_SIZE - 1u);
  bucket1 = (u32ptr(pc1) >> 2) & (HOTCOUNT_SIZE - 1u);
  assert(bucket0 == bucket1);
  assert(hotcount_setl(g, L, pc0, 3));
  assert(main_tg->hotcount[bucket0] == 3u);
  assert(G2GG(g)->hotcount[bucket0] == (HotCount)(0x7100u + bucket0));

  /* A parked peer may be filled by the remote leader. A bare foreign apply
  ** lacks that certificate and must leave both buckets and generation alone. */
  lj_tg_init_thread(g, &peer, NULL, 0);
  lj_tg_tid_rel(&peer, lj_thr_newid());
  lj_native_enter(&peer);
  lj_tg_attach(g, &peer);
  assert(gc2_n_threads_acq(g) == 2u);
  for (i = 0; i < HOTCOUNT_SIZE; i++)
    peer.hotcount[i] = (HotCount)(0x3300u + i);
  {
    uint64_t peer_applied =
      lj_tg_hotcount_applied_generation_acq(&peer);
    jit_param_rel(J, JIT_P_hotloop, 11);
    next = lj_dispatch_hotcount_publish(g);
    assert(next == generation + 1u);
    lj_safepoint_apply_tg(g, &peer, LJ_GC2_HS_RESET_HOTCOUNT);
    assert(lj_tg_hotcount_applied_generation_acq(&peer) == peer_applied);
    for (i = 0; i < HOTCOUNT_SIZE; i++)
      assert(peer.hotcount[i] == (HotCount)(0x3300u + i));
  }
  value = (HotCount)(11u * HOTCOUNT_LOOP - 1u);
  assert(lj_gc2_handshake(g, LJ_GC2_HS_RESET_HOTCOUNT) == 2u);
  generation = next;
  assert_filled(main_tg, value, generation);
  assert_filled(&peer, value, generation);
  assert(gc2_hs_pending_acq(g) == 0);

#if LJ_TARGET_X64
  /* A suspended, non-native peer cannot ACK anything. A parameter update
  ** must complete without claiming its poll or writing its private array. */
  (void)lj_native_leave_tg(&peer);
  jit_param_rel(J, JIT_P_hotloop, 19);
  lj_dispatch_init_hotcount(g);
  assert(gc2_hs_pending_acq(g) == 0);
  assert(lj_tg_reqmask_acq(&peer) == 0 && lj_tg_poll_acq(&peer) == 0);
  assert_filled(&peer, value, generation);
  lj_native_enter(&peer);
  generation++;
  value = (HotCount)(19u * HOTCOUNT_LOOP - 1u);
  assert_filled(main_tg, value, generation);

  /* Simulate a peer publishing a fresh template. The interpreter must
  ** preserve decoded arguments and consume it before using the bucket. */
  assert(luaL_dostring(L, "return function(a, b) return a*10+b end") == 0);
  lua_pushinteger(L, 8);
  lua_pushinteger(L, 3);
  jit_param_rel(J, JIT_P_hotloop, 21);
  generation = lj_dispatch_hotcount_publish(g);
  assert(lj_tg_hotcount_applied_generation_acq(main_tg) != generation);
  assert(lua_pcall(L, 2, 1, 0) == 0);
  assert(lua_tointeger(L, -1) == 83);
  lua_pop(L, 1);
  assert(lj_tg_hotcount_applied_generation_acq(main_tg) == generation);
  test_lazy_loop_resets(L);
  generation = desired_generation(g);
#endif

  /* Runtime collision writes are isolated even when another live TG hashes the
  ** same PC. */
  peer.hotcount[bucket0] = 99u;
  assert(hotcount_setl(g, L, pc1, 5));
  assert(main_tg->hotcount[bucket0] == 5u);
  assert(peer.hotcount[bucket0] == 99u);

  /* Turning off does not reset. Turning back on advances one generation.
  ** A TG-local VM can publish both while a non-native peer is paused. */
#if LJ_DISPATCH_TG_ONLY
  ljt_lua_loadstring(L, "local function f(x) return x + 1 end return f");
  (void)lj_native_leave_tg(&peer);
  assert(!lj_tg_dispatch_events_pending(&peer));
  {
    uint64_t epoch = gc2_hs_epoch_acq(g);
    GCproto *pt = funcproto(funcV(L->top-1));
    /* There is no trace to retire. This peer cannot acknowledge a
    ** scoped flush, including for the uncompiled child. */
    assert(luaJIT_setmode(L, -1, LUAJIT_MODE_ALLFUNC | LUAJIT_MODE_OFF));
    assert(proto_jit_disabled_acq(pt));
    assert(luaJIT_setmode(L, -1, LUAJIT_MODE_ALLFUNC | LUAJIT_MODE_FLUSH));
    assert(luaJIT_setmode(L, -1, LUAJIT_MODE_ALLFUNC | LUAJIT_MODE_ON));
    assert(!proto_jit_disabled_acq(pt));
    assert(gc2_hs_epoch_acq(g) == epoch);
    lua_pop(L, 1);
  }
#endif
  assert(luaJIT_setmode(L, 0, LUAJIT_MODE_OFF|LUAJIT_MODE_ENGINE) == 1);
  assert(desired_generation(g) == generation);
#if LJ_DISPATCH_TG_ONLY
  assert(lj_tg_dispatch_events_pending(&peer));
  assert(!lj_tg_dispatch_events_pending(main_tg));
  assert(!lj_tg_poll_acq(&peer) && !lj_tg_reqmask_acq(&peer));
#endif
  for (i = 0; i < HOTCOUNT_SIZE; i++) {
    main_tg->hotcount[i] = (HotCount)(0x4400u + i);
    peer.hotcount[i] = (HotCount)(0x5500u + i);
  }
  jit_param_rel(J, JIT_P_hotloop, 13);
  assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ON|LUAJIT_MODE_ENGINE) == 1);
  generation++;
  value = (HotCount)(13u * HOTCOUNT_LOOP - 1u);
  assert(desired_generation(g) == generation);
  assert_filled(main_tg, value, generation);
#if LJ_DISPATCH_TG_ONLY
  assert(!lj_tg_dispatch_events_pending(main_tg));
  assert(!lj_tg_dispatch_events_pending(&peer));
  assert(!lj_tg_poll_acq(&peer) && !lj_tg_reqmask_acq(&peer));
  for (i = 0; i < HOTCOUNT_SIZE; i++)
    assert(peer.hotcount[i] == (HotCount)(0x5500u + i));
  lj_native_enter(&peer);
  /* Explicit counted composition remains synchronous. */
  assert(lj_gc2_handshake(g, LJ_GC2_HS_REDISPATCH |
                          LJ_GC2_HS_RESET_HOTCOUNT) == 2u);
#endif
  assert_filled(&peer, value, generation);
  for (i = 0; i < HOTCOUNT_SIZE; i++)
    assert(G2GG(g)->hotcount[i] == (HotCount)(0x7100u + i));

  /* Prototype/function enable and scoped flush retain their bytecode/trace
  ** semantics without manufacturing a universe-wide reset generation. */
  assert(luaL_dostring(L,
    "local f = function(x) return x + 1 end "
    "jit.off(f); jit.on(f); jit.flush(f)") == 0);
  assert(desired_generation(g) == generation);

  /* STOPREQ composition must retain both semantics: every TG applies the new
  ** generation before hs_pending reaches zero, then keeps its one-shot stop
  ** edge independently armed. */
  jit_param_rel(J, JIT_P_hotloop, 17);
  next = lj_dispatch_hotcount_publish(g);
  value = (HotCount)(17u * HOTCOUNT_LOOP - 1u);
  assert(lj_gc2_handshake(g,
    LJ_GC2_HS_RESET_HOTCOUNT|LJ_GC2_HS_STOPREQ) == 2u);
  assert(gc2_hs_pending_acq(g) == 0);
  assert_filled(main_tg, value, next);
  assert_filled(&peer, value, next);
  assert(lj_tg_flags_all_acq(main_tg, TGF_STOPREQ|TGF_STOPREQ_FRESH));
  assert(lj_tg_flags_all_acq(&peer, TGF_STOPREQ|TGF_STOPREQ_FRESH));
  clear_stopreq(main_tg);
  clear_stopreq(&peer);

  lj_tg_detach(g, &peer);
  assert(gc2_n_threads_acq(g) == 1u);
  assert(lj_tg_reclaim_dead(g) == 1u);
  assert(lj_tg_fini_thread(g, &peer));

  test_attach_generation_window(g, J);
  lua_close(L);
  test_shared_proto_flags();
  printf("t-jit-hotcount-generation OK: TG-local generations and attach closure verified\n");
  return 0;
}
