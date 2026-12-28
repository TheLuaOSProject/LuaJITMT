/*
** Deterministic IDLE retired-body reclaim versus late native-entry regression.
*/

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_bc.h"
#include "lj_func.h"
#include "lj_gc2.h"
#include "lj_safepoint.h"
#include "lj_tab.h"
#include "lj_thr.h"
#include "lj_tg.h"
#include "lj_trace.h"

#include "../lib/lua_fixture_helpers.h"

#if !defined(LJ_GC2_TEST_HELPERS) && !defined(LJ_TRACE_TEST_HELPERS)
#error "t-jit-idle-reclaim-entry requires GC2 or trace test helpers"
#endif

#if LJ_TARGET_X64
typedef struct IdleReclaimCtx {
  global_State *g;
  uint64_t epoch;
  uint32_t reclaimed;
  uint32_t done;
} IdleReclaimCtx;

static uint32_t native_hits;

typedef struct PatchedPC {
  BCIns *pc;
  BCIns original;
} PatchedPC;

static void *idle_reclaim_main(void *arg)
{
  IdleReclaimCtx *ctx = (IdleReclaimCtx *)arg;
  ctx->reclaimed = lj_gc2_reclaim_retired(ctx->g, ctx->epoch);
  la_store32_rel(&ctx->done, 1);
  return NULL;
}

static void publish_ptr(lua_State *L, const char *name, void *p)
{
  lua_pushlightuserdata(L, p);
  lua_setglobal(L, name);
}

static void wait_for_idle_reclaim_pause(IdleReclaimCtx *ctx)
{
  uint32_t i;
  for (i = 0; i < 10000000u; i++) {
    if (lj_gc2_test_idle_reclaim_paused())
      return;
    assert(la_load32_acq(&ctx->done) == 0);
    (void)lj_thr_retry_yield(NULL);
  }
  assert(!"IDLE reclaimer did not reach post-JIT-quiescence hook");
}

static GCproto *global_proto(lua_State *L, const char *name)
{
  GCfunc *fn;
  GCproto *pt;
  lua_getglobal(L, name);
  assert(lua_isfunction(L, -1));
  fn = funcV(L->top - 1);
  assert(isluafunc(fn));
  pt = funcproto(fn);
  lua_pop(L, 1);
  return pt;
}

static int proto_has_op(GCproto *pt, BCOp want)
{
  BCIns *bc = proto_bc(pt);
  BCPos i;
  for (i = 0; i < pt->sizebc; i++)
    if (bc_op((BCIns)la_load32_acq((const uint32_t *)&bc[i])) == want)
      return 1;
  return 0;
}

static PatchedPC patch_first_op(lua_State *L, const char *name, BCOp want)
{
  GCproto *pt = global_proto(L, name);
  BCIns *bc = proto_bc(pt);
  PatchedPC patch = { NULL, 0 };
  BCPos i;
  for (i = 0; i < pt->sizebc; i++) {
    BCIns ins = (BCIns)la_load32_acq((const uint32_t *)&bc[i]);
    if (bc_op(ins) == want) {
      patch.pc = &bc[i];
      patch.original = ins;
      proto_jit_startins_rel(pt, patch.pc, ins);
      bc_publish(patch.pc, BCINS_AD(BC_JLOOP, bc_a(ins), 1));
      return patch;
    }
  }
  assert(!"requested bytecode opcode not found");
  return patch;
}

static void restore_patch(PatchedPC *patch)
{
  assert(patch && patch->pc && patch->original != 0);
  bc_publish(patch->pc, patch->original);
}


#if LJ_HASJIT && LJ_GC64 && defined(LJ_GC2_TEST_HELPERS)
typedef struct IdleReadRace {
  global_State *g;
  lua_State *peer;
  TGState *reader;
  GCtab *tab;
  TValue *oldarray;
  uint32_t ready;
  uint32_t paused;
  uint32_t release;
} IdleReadRace;

static IdleReadRace *idle_read_race;

static void wait_idle_read_flag(uint32_t *flag)
{
  uint32_t i;
  for (i = 0; i < 10000000u; i++) {
    if (la_load32_acq(flag))
      return;
    (void)sched_yield();
  }
  assert(!"IDLE read fixture failed to reach the expected stage");
}

static void pause_idle_read(lua_State *L, GCtab *tab, cTValue *value)
{
  IdleReadRace *race = idle_read_race;
  if (tab != race->tab || la_load32_acq(&race->paused))
    return;
  assert(G(L) == race->g && tvisstr(value));
  assert(strV(value)->len == 3);
  assert(lj_tg_load_jit_base(race->reader));
  assert(gc2_phase_acq(race->g) == LJ_GC2_IDLE);
  la_store32_rel(&race->paused, 1);
  wait_idle_read_flag(&race->release);
  /* Both authoritative source slots were replaced and the vector retired.
  ** Native entry still owns the old body through this last native use. */
  assert(strV(value)->len == 3);
}

static void *resize_during_idle_read(void *ud)
{
  IdleReadRace *race = (IdleReadRace *)ud;
  lua_State *L = race->peer;
  uint32_t i;
  TValue snapshot;
  assert(lj_threading_attach(L));
  lj_native_enter(L2TG(L));
  la_store32_rel(&race->ready, 1);
  wait_idle_read_flag(&race->paused);
  (void)lj_native_leave(L);

  lj_tv_load_acq(&snapshot, &race->reader->tmptv);
  assert(tvistab(&snapshot) && tabV(&snapshot) == race->tab);
  assert(lj_tg_load_jit_base(race->reader));
  assert(gc2_smr_readers_acq(race->g) == 0);
  lj_tab_resize(L, race->tab, 257, 0);
  assert(lj_tab_array_acq(race->tab) != race->oldarray);
  lua_pushliteral(L, "surviving");
  lua_rawseti(L, 1, 1);
  lua_pushliteral(L, "surviving");
  lua_rawseti(L, 1, 2);
  assert(!lj_gc2_test_idle_reclaim_enter(race->g));
  assert(gc2_phase_acq(race->g) == LJ_GC2_IDLE);
  assert(lj_tg_load_jit_base(race->reader));

  /* A stale generation must refuse before publishing the old result. The
  ** subsequent authoritative lookup sees the replacement under its lease. */
  lj_tab_test_forjit_result_pause();
  la_store32_rel(&race->release, 1);
  lj_native_enter(L2TG(L));
  for (i = 0; i < 10000000u; i++) {
    if (lj_tab_test_forjit_result_paused())
      break;
    (void)lj_thr_retry_yield(NULL);
  }
  assert(i < 10000000u);
  lj_tv_load_acq(&snapshot, &race->reader->tmptv);
  assert(tvisstr(&snapshot) && strV(&snapshot)->len == 9);
  lj_tab_test_forjit_result_release();
  (void)lj_native_leave(L);
  lj_threading_detach(L, 1);
  return NULL;
}

static void check_idle_read_generation(lua_State *L)
{
  IdleReadRace race = { 0 };
  pthread_t peer;
  int base = lua_gettop(L), tabidx, fnidx, i;
  race.g = G(L);
  race.reader = L2TG(L);
  ljt_lua_dostring(L,
    "local th = require('threading')\n"
    "assert(th.spawn(function() return true end):join(5))\n"
    "jit.flush()\n"
    "jit.opt.start('hotloop=1', 'hotexit=1')\n"
    "function __idle_read_generation(t, n)\n"
    "  local s = 0\n"
    "  for j = 1, n do s = s + #t[j % 2 + 1] end\n"
    "  return s\n"
    "end\n");
  lua_getglobal(L, "__idle_read_generation");
  fnidx = lua_gettop(L);
  lua_createtable(L, 64, 0);
  tabidx = lua_gettop(L);
  race.tab = tabV(L->top - 1);
  race.oldarray = lj_tab_array_acq(race.tab);
  lua_pushliteral(L, "old");
  lua_rawseti(L, tabidx, 1);
  lua_pushliteral(L, "old");
  lua_rawseti(L, tabidx, 2);
  race.peer = lua_newthread(L);
  lua_pushvalue(L, tabidx);
  lua_xmove(L, race.peer, 1);
  for (i = 0; i < 20; i++) {
    lua_pushvalue(L, fnidx);
    lua_pushvalue(L, tabidx);
    lua_pushinteger(L, 64);
    ljt_lua_pcall(L, 2, 1, "IDLE read warmup");
    assert(lua_tointeger(L, -1) == 192);
    lua_pop(L, 1);
  }
  assert(proto_has_op(global_proto(L, "__idle_read_generation"), BC_JFORL));
  assert(gc2_phase_acq(race.g) == LJ_GC2_IDLE);
  assert(lj_gc2_test_idle_reclaim_enter(race.g));
  lj_gc2_test_idle_reclaim_leave(race.g);
  idle_read_race = &race;
  lj_tab_test_set_jit_idle_read_hook(pause_idle_read);
  lj_native_enter(race.reader);
  assert(pthread_create(&peer, NULL, resize_during_idle_read, &race) == 0);
  wait_idle_read_flag(&race.ready);
  (void)lj_native_leave(L);
  lua_pushvalue(L, fnidx);
  lua_pushvalue(L, tabidx);
  lua_pushinteger(L, 64);
  ljt_lua_pcall(L, 2, 1, "IDLE read generation changed");
  /* The interpreter executed exactly one old-value read before native
  ** entry; every native read, including the stale-generation retry, sees
  ** the longer replacement. */
  assert(lua_tointeger(L, -1) == 3 + 63 * 9);
  assert(pthread_join(peer, NULL) == 0);
  lj_tab_test_set_jit_idle_read_hook(NULL);
  idle_read_race = NULL;
  lua_settop(L, base);
}
#endif

typedef struct FirstAttach {
  lua_State *child;
  uint32_t done;
} FirstAttach;

static void *first_attach(void *data)
{
  FirstAttach *run = (FirstAttach *)data;
  assert(lj_threading_attach(run->child));
  lj_threading_detach(run->child, 1);
  la_store32_rel(&run->done, 1);
  return NULL;
}

static void check_first_attach_retirement(void)
{
  lua_State *L = luaL_newstate();
  FirstAttach run = {0};
  global_State *g;
  TGState *tg;
  pthread_t entrant;
  uint64_t epoch;
  assert(L);
  g = G(L);
  tg = L2TG(L);
  luaL_openlibs(L);
  lua_gc(L, LUA_GCSTOP, 0);
  ljt_lua_dostring(L,
    "jit.opt.start('hotloop=1'); local t={0}\n"
    "local function sum(n) local s=0; for i=1,n do s=s+i end; t[1]=s; return t[1] end\n"
    "for i=1,10 do assert(sum(32)==528) end\n"
    "return sum");
  assert(lua_isfunction(L, -1) && lj_trace_hasany(g) && !mt_active_acq(g));
  run.child = lua_newthread(L);
  epoch = gc2_hs_epoch_acq(g);
  lj_native_enter(tg);
  lj_gc2_test_idle_reclaim_pause_after_jit_quiescence();
  assert(pthread_create(&entrant, NULL, first_attach, &run) == 0);
  while (!lj_gc2_test_idle_reclaim_paused()) {
    assert(!la_load32_acq(&run.done));
    sched_yield();
  }
  assert(gc2_hs_epoch_acq(g) > epoch);
  assert(gc2_hs_actions_acq(g) == (LJ_GC2_HS_EXIT_TRACES|LJ_GC2_HS_FLUSHJ));
  (void)lj_native_leave(L);
  lua_pushvalue(L, -2);
  lua_pushinteger(L, 64);
  ljt_lua_pcall(L, 1, 1, "execute during first-attach retirement");
  assert(lua_tointeger(L, -1) == 2080);
  lua_pop(L, 1);
  lua_newtable(L);
  for (int i = 1; i <= 80; i++) {
    lua_pushinteger(L, i * 7);
    lua_rawseti(L, -2, i);
  }
  assert(lua_objlen(L, -1) == 80);
  lua_rawgeti(L, -1, 79);
  assert(lua_tointeger(L, -1) == 553);
  lua_pop(L, 2);
  lua_newtable(L);
  lua_pushvalue(L, -1);
  assert(lua_setupvalue(L, 1, 1) != NULL);
  lua_pushvalue(L, 1);
  lua_pushinteger(L, 8);
  ljt_lua_pcall(L, 1, 1, "run with replaced upvalue after first-attach flush");
  assert(lua_tointeger(L, -1) == 36);
  lua_pop(L, 1);
  lua_rawgeti(L, -1, 1);
  assert(lua_tointeger(L, -1) == 36);
  lua_pop(L, 2);
  assert(lj_gc2_test_idle_reclaim_paused() && !la_load32_acq(&run.done));
  lj_gc2_test_idle_reclaim_release();
  assert(pthread_join(entrant, NULL) == 0);
  assert(mt_active_acq(g) && la_load32_acq(&run.done));
  lua_close(L);
}

typedef struct IdleFlushPeer {
  IdleReclaimCtx reclaim;
  lua_State *peer;
  TraceNo target;
  uint32_t ready, start, flush_actions, attempted;
} IdleFlushPeer;

static IdleFlushPeer *idle_flush_peer;

static void pause_after_retire_publication(global_State *g, GCtrace *T)
{
  IdleFlushPeer *run = idle_flush_peer;
  if (g != run->reclaim.g || trace_traceno_acq(T) != run->target) return;
  assert(trace_retired_link_listed_acq(T) && la_load64_acq(&T->retire_epoch));
  assert(gc2_smr_readers_acq(g) == 0);
  lj_gc2_test_idle_reclaim_release();
  while (!la_load32_acq(&run->attempted))
    sched_yield();
  assert(gc2_phase_acq(g) == LJ_GC2_IDLE && trace_retired_link_listed_acq(T));
}

static void *idle_flush_reclaim(void *arg)
{
  IdleFlushPeer *run = (IdleFlushPeer *)arg;
  if (run->peer) {
    assert(lj_threading_attach(run->peer));
    lj_native_enter(L2TG(run->peer));
  }
  la_store32_rel(&run->ready, 1);
  while (!la_load32_acq(&run->start))
    sched_yield();
  (void)idle_reclaim_main(&run->reclaim);
  if (run->flush_actions) {
    global_State *g = run->reclaim.g;
    uint32_t cycle = gc2_cycle_acq(g);
    assert(gc2_smr_reclaiming_acq(g) == LJ_GC2_SMR_OPEN);
    assert(gc2_hs_actions_acq(g) == run->flush_actions &&
           gc2_hs_leader_acq(g) != 0);
    lj_gc2_mark_begin(g);
    assert(gc2_cycle_leader_acq(g) != 0 && gc2_cycle_acq(g) == cycle &&
           gc2_worker_active_acq(g) == 0 && gc2_phase_acq(g) == LJ_GC2_IDLE);
    la_store32_rel(&run->attempted, 1);
  }
  if (run->peer) {
    (void)lj_native_leave(run->peer);
    lj_threading_detach(run->peer, 1);
  }
  return NULL;
}

static void check_live_upvalue_invalidation(int shared, int overlap)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  IdleFlushPeer run = {0};
  global_State *g = G(L);
  GCproto *pt;
  TraceNo tr;
  pthread_t collector;
  lua_gc(L, LUA_GCSTOP, 0);
  ljt_lua_dostring(L,
    "jit.opt.start('hotloop=1')\n"
    "local value = 3\n"
    "return function(n)\n"
    "  local s = 0; for i=1,n do s = s + value end; return s\n"
    "end, require('jit.util').traceinfo");
  pt = funcproto(funcV(L->top-2));
  if (shared) run.peer = lua_newthread(L);
  if (overlap) run.flush_actions = LJ_SAFEPOINT_FULL_FLUSH;
  run.reclaim.g = g;
  assert(pthread_create(&collector, NULL, idle_flush_reclaim, &run) == 0);
  while (!la_load32_acq(&run.ready))
    (void)lj_thr_retry_yield(L);
  for (int i=0; i<8; i++) {
    lua_pushvalue(L, 1);
    lua_pushinteger(L, 80);
    ljt_lua_pcall(L, 1, 1, "warm captured value");
    assert(lua_tointeger(L, -1) == 240);
    lua_pop(L, 1);
  }
  tr = proto_trace_acq(pt);
  assert(tr != 0 && proto_has_op(pt, BC_JFORL));
  if (overlap) {
    run.target = tr;
    idle_flush_peer = &run;
    lj_trace_test_set_idle_flush_hook(pause_after_retire_publication);
  }
  run.reclaim.epoch = lj_gc2_retire_epoch(g) + 1u;
  lj_gc2_test_idle_reclaim_pause_after_jit_quiescence();
  la_store32_rel(&run.start, 1);
  wait_for_idle_reclaim_pause(&run.reclaim);
  lua_pushinteger(L, 5);
  assert(lua_setupvalue(L, 1, 1) != NULL);
  if (shared && LJ_HAS_X64_MT_JIT_HELPERS) {
    /* The surviving root reads its upvalue at run time. Exercise the same
    ** interrupted retirement through the explicit public flush operation. */
    assert(proto_trace_acq(pt) == tr && proto_has_op(pt, BC_JFORL));
    lua_pushvalue(L, 1);
    lua_pushinteger(L, 80);
    ljt_lua_pcall(L, 1, 1, "read changed upvalue before flush");
    assert(lua_tointeger(L, -1) == 400);
    lua_pop(L, 1);
    assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_FLUSH));
  }
  assert(!proto_has_op(pt, BC_JFORL));
  lua_pushvalue(L, 2);
  lua_pushinteger(L, tr);
  ljt_lua_pcall(L, 1, 1, "inspect invalidated trace");
  assert(lua_isnil(L, -1));
  lua_pop(L, 1);
  lua_pushvalue(L, 1);
  lua_pushinteger(L, 80);
  ljt_lua_pcall(L, 1, 1, "execute changed captured value");
  assert(lua_tointeger(L, -1) == 400);
  lua_pop(L, 1);
  if (overlap) {
    assert(la_load32_acq(&run.attempted));
    lj_trace_test_set_idle_flush_hook(NULL);
    idle_flush_peer = NULL;
  } else {
    assert(lj_gc2_test_idle_reclaim_paused());
    lj_gc2_test_idle_reclaim_release();
  }
  assert(pthread_join(collector, NULL) == 0);
  for (unsigned i=0; i<LJ_FLUSH_EPOCHS+8u; i++)
    lua_gc(L, LUA_GCCOLLECT, 0);
  assert(lj_gc2_smr_read_try(g));
  assert(trace_retired_head_acq(L2J(L)) == NULL);
  lj_gc2_smr_read_leave(g);
  lua_close(L);
}

static void check_sum(lua_State *L, int fn, int multiple)
{
  lua_pushvalue(L, fn);
  lua_pushinteger(L, 64);
  ljt_lua_pcall(L, 1, 1, "run scoped trace");
  assert(lua_tointeger(L, -1) == 2080 * multiple);
  lua_pop(L, 1);
}

static void check_scoped_flush(int overlap)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  IdleFlushPeer run = {0};
  GCproto *pt[4];
  TraceNo tr[4], side;
  pthread_t collector;
  int i, warm;
  lua_gc(L, LUA_GCSTOP, 0);
  ljt_lua_dostring(L,
    "jit.opt.start('hotloop=1', 'hotexit=1')\n"
    "local function parent(n)\n"
    "  local s=0; for i=1,n do s=s+i end\n"
    "  return s, function(m) local t=0; for j=1,m do t=t+2*j end; return t end\n"
    "end\n"
    "local _, child = parent(0)\n"
    "local function other(n) local s=0; for i=1,n do s=s+3*i end; return s end\n"
    "local function last(n, flip)\n"
    "  local s=0; for i=1,n do s=s+4*i; if flip and i%4==0 then s=s+1 end end\n"
    "  return s\n"
    "end\n"
    "return parent, child, other, last, jit.flush, require('jit.util').traceinfo");
  run.peer = lua_newthread(L);
  run.reclaim.g = G(L);
  if (overlap) run.flush_actions = LJ_SAFEPOINT_SCOPED_FLUSH;
  assert(pthread_create(&collector, NULL, idle_flush_reclaim, &run) == 0);
  while (!la_load32_acq(&run.ready))
    (void)lj_thr_retry_yield(L);
  for (i = 0; i < 4; i++) {
    for (warm = 0; warm < 8; warm++) check_sum(L, 1+i, 1+i);
    pt[i] = funcproto(funcV(L->base+i));
    tr[i] = proto_trace_acq(pt[i]);
    assert(tr[i] && proto_has_op(pt[i], BC_JFORL));
  }
  for (warm = 0; warm < 64; warm++) {
    lua_pushvalue(L, 4);
    lua_pushinteger(L, 64);
    lua_pushboolean(L, 1);
    ljt_lua_pcall(L, 2, 1, "warm a scoped side trace");
    assert(lua_tointeger(L, -1) == 8336);
    lua_pop(L, 1);
  }
  side = trace_nextside_acq(traceref(L2J(L), tr[3]));
  assert(side != 0 && trace_root_acq(traceref(L2J(L), side)) == tr[3]);
  run.reclaim.epoch = lj_gc2_retire_epoch(G(L)) + 1u;
  lj_gc2_test_idle_reclaim_pause_after_jit_quiescence();
  la_store32_rel(&run.start, 1);
  wait_for_idle_reclaim_pause(&run.reclaim);

  lua_pushvalue(L, 5);
  lua_pushinteger(L, tr[3]);
  ljt_lua_pcall(L, 1, 0, "flush one trace by number");
  assert(!proto_has_op(pt[3], BC_JFORL));
  lua_pushvalue(L, 6);
  lua_pushinteger(L, side);
  ljt_lua_pcall(L, 1, 1, "inspect the flushed side trace");
  assert(lua_isnil(L, -1));
  lua_pop(L, 1);
  for (i = 0; i < 3; i++) assert(proto_trace_acq(pt[i]) == tr[i]);
  assert(luaJIT_setmode(L, 1, LUAJIT_MODE_ALLSUBFUNC|LUAJIT_MODE_OFF));
  assert(!proto_has_op(pt[1], BC_JFORL) && (proto_flags_acq(pt[1]) & PROTO_NOJIT));
  assert(proto_trace_acq(pt[0]) == tr[0] && !(proto_flags_acq(pt[0]) & PROTO_NOJIT));
  if (overlap) {
    run.target = tr[0];
    idle_flush_peer = &run;
    lj_trace_test_set_idle_flush_hook(pause_after_retire_publication);
  }
  lua_pushvalue(L, 5);
  lua_pushvalue(L, 1);
  ljt_lua_pcall(L, 1, 0, "flush one function");
  assert(!proto_has_op(pt[0], BC_JFORL) && !(proto_flags_acq(pt[0]) & PROTO_NOJIT));
  assert(proto_trace_acq(pt[2]) == tr[2] && proto_has_op(pt[2], BC_JFORL));
  check_sum(L, 2, 2);
  check_sum(L, 3, 3);
  assert(luaJIT_setmode(L, 1, LUAJIT_MODE_ALLFUNC|LUAJIT_MODE_ON));
  assert(!(proto_flags_acq(pt[1]) & PROTO_NOJIT));
  if (overlap) {
    assert(la_load32_acq(&run.attempted));
    lj_trace_test_set_idle_flush_hook(NULL);
    idle_flush_peer = NULL;
  } else {
    assert(lj_gc2_test_idle_reclaim_paused());
    lj_gc2_test_idle_reclaim_release();
  }
  assert(pthread_join(collector, NULL) == 0);
  for (warm = 0; warm < 8; warm++) check_sum(L, 2, 2);
  assert(proto_has_op(pt[1], BC_JFORL));
  lua_close(L);
}

int main(void)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  IdleReclaimCtx ctx;
  PatchedPC loop_patch, ret_patch, itern_patch;
  TraceNo unrelated;
  pthread_t reclaimer;
  int cache_base, jfuncf_idx, loop_idx, ret_idx, itern_idx, itern_input_idx;
  int probe_idx, generic_idx, generic_input_idx;

  assert(g != NULL);
  lua_gc(L, LUA_GCSTOP, 0);
  publish_ptr(L, "__idle_reclaim_vmstate", &G2TG(g)->vmstate);
  publish_ptr(L, "__idle_reclaim_hits", &native_hits);
  /* FFI counters witness native execution on either side of the pause. The
  ** scalar and generic loops below check interpreter recovery during it. */
  ljt_lua_dostring(L,
    "jit.flush()\n"
    "jit.on()\n"
    "jit.opt.start('hotloop=1','hotexit=1')\n"
    "local ffi = require('ffi')\n"
    "local bit = require('bit')\n"
    "local util = require('jit.util')\n"
    "local vmstate = ffi.cast('volatile int32_t *', __idle_reclaim_vmstate)\n"
    "local hits = ffi.cast('volatile uint32_t *', __idle_reclaim_hits)\n"
    "do\n"
    "  local f = function(n) local x=0; for i=1,n do x=x+i end; return x end\n"
    "  local loaded = assert(loadstring(string.dump(f)))\n"
    "  for _ = 1, 20 do assert(loaded(40) == 820) end\n"
    "end\n"
    "function __idle_reclaim_probe(n)\n"
    "  local x = 0\n"
    "  for i = 1, n do\n"
    "    hits[0] = hits[0] + bit.rshift(bit.bnot(vmstate[0]), 31)\n"
    "    x = x + i\n"
    "  end\n"
    "  return x\n"
    "end\n"
    "for _ = 1, 20 do assert(__idle_reclaim_probe(400) == 80200) end\n"
    "function __idle_reclaim_closed_probe(n)\n"
    "  local x = 0\n"
    "  for i = 1, n do x = x + i end\n"
    "  return x\n"
    "end\n"
    "for _ = 1, 20 do assert(__idle_reclaim_closed_probe(400) == 80200) end\n"
    "local function idle_generic_iter(limit, i)\n"
    "  i = i + 1\n"
    "  if i <= limit then return i, i * 11 end\n"
    "end\n"
    "generic_input = 5\n"
    "function __idle_reclaim_generic(limit)\n"
    "  local n, x = 0, 0\n"
    "  for _, v in idle_generic_iter, limit, 0 do\n"
    "    n, x = n + 1, x + v\n"
    "  end\n"
    "  return n, x\n"
    "end\n"
    "for _ = 1, 20 do\n"
    "  local n, x = __idle_reclaim_generic(generic_input)\n"
    "  assert(n == 5 and x == 165)\n"
    "end\n"
    "function __idle_reclaim_jfuncf(x) return x * 3 + 1 end\n"
    "for i = 1, 200 do assert(__idle_reclaim_jfuncf(i) == i * 3 + 1) end\n"
    "function __idle_shadow_loop(n)\n"
    "  local i, x = 0, 0\n"
    "  while i < n do i, x = i + 1, x + i end\n"
    "  return i, x\n"
    "end\n"
    "jit.off(__idle_shadow_loop, true)\n"
    "function __idle_shadow_ret(x) return x + 7 end\n"
    "jit.off(__idle_shadow_ret, true)\n"
    "idle_shadow_input = {11, 22, 33, 44, 55}\n"
    "local idle_real_next = next\n"
    "local next = idle_real_next\n"
    "function idle_next_wrapper(t, k) return idle_real_next(t, k) end\n"
    "jit.off(idle_next_wrapper, true)\n"
    "function __idle_shadow_set_next(f) next = f end\n"
    "function __idle_shadow_itern(t)\n"
    "  local n, x = 0, 0\n"
    "  for _, v in next, t do n, x = n + 1, x + v end\n"
    "  return n, x\n"
    "end\n"
    "jit.off(__idle_shadow_itern, true)\n"
    "assert(util.traceinfo(1) and util.traceinfo(2),\n"
    "       'IDLE numeric/generic entry probes did not trace')\n");
  assert(gc2_phase_acq(g) == LJ_GC2_IDLE);
  assert(gc2_jit_phase_gate_acq(g) != 0);
  assert(la_load32_acq(&native_hits) != 0);
  {
    int i;
    for (i = 1; i <= 200; i++) {
      lua_getglobal(L, "__idle_reclaim_jfuncf");
      lua_pushinteger(L, i);
      ljt_lua_pcall(L, 1, 1, "JFUNCF C-entry warmup");
      assert(lua_tointeger(L, -1) == i * 3 + 1);
      lua_pop(L, 1);
    }
  }
  assert(proto_has_op(global_proto(L, "__idle_reclaim_jfuncf"), BC_JFUNCF));
  loop_patch = patch_first_op(L, "__idle_shadow_loop", BC_LOOP);
  if (proto_has_op(global_proto(L, "__idle_shadow_ret"), BC_RET1))
    ret_patch = patch_first_op(L, "__idle_shadow_ret", BC_RET1);
  else if (proto_has_op(global_proto(L, "__idle_shadow_ret"), BC_RET))
    ret_patch = patch_first_op(L, "__idle_shadow_ret", BC_RET);
  else
    ret_patch = patch_first_op(L, "__idle_shadow_ret", BC_RET0);
  assert(proto_has_op(global_proto(L, "__idle_shadow_itern"), BC_ISNEXT));
  itern_patch = patch_first_op(L, "__idle_shadow_itern", BC_ITERN);
  unrelated = proto_trace_acq(global_proto(L, "__idle_reclaim_closed_probe"));
  assert(unrelated && trace_runnable_acq(traceref(L2J(L), unrelated), unrelated));
  bc_publish(itern_patch.pc, BCINS_AD(BC_JLOOP, bc_a(itern_patch.original), unrelated));
  if (!lj_gc2_test_idle_reclaim_enter(g)) {
    fprintf(stderr,
      "idle reclaim preflight failed: state=%u phase=%u worker=%u assist=%u "
      "weakdrain=%u weakwrite=%u veto=%d gate=%u active=%d\n",
      (unsigned)g->gc.state, gc2_phase_acq(g), gc2_worker_active_acq(g),
      gc2_assist_active_acq(g), gc2_weak_drain_active_acq(g),
      gc2_weak_write_active_acq(g), lj_gc2_activation_reclaim_veto(g),
      gc2_jit_phase_gate_acq(g), lj_tg_any_jit_active(g));
    assert(0);
  }
  lj_gc2_test_idle_reclaim_leave(g);

  /* Keep the entry-probe functions and inputs rooted on the Lua stack. */
  cache_base = lua_gettop(L);
  lua_getglobal(L, "__idle_reclaim_jfuncf");
  jfuncf_idx = lua_gettop(L);
  lua_getglobal(L, "__idle_shadow_loop");
  loop_idx = lua_gettop(L);
  lua_getglobal(L, "__idle_shadow_ret");
  ret_idx = lua_gettop(L);
  lua_getglobal(L, "__idle_shadow_itern");
  itern_idx = lua_gettop(L);
  lua_getglobal(L, "idle_shadow_input");
  itern_input_idx = lua_gettop(L);
  lua_getglobal(L, "__idle_reclaim_closed_probe");
  probe_idx = lua_gettop(L);
  assert(lua_isfunction(L, jfuncf_idx));
  assert(lua_isfunction(L, loop_idx));
  assert(lua_isfunction(L, ret_idx));
  assert(lua_isfunction(L, itern_idx));
  assert(lua_istable(L, itern_input_idx));
  assert(lua_isfunction(L, probe_idx));

  ctx.g = g;
  ctx.epoch = lj_gc2_retire_epoch(g) + 1u;
  ctx.reclaimed = ~(uint32_t)0;
  ctx.done = 0;
  la_store32_rel(&native_hits, 0);
  gc2_jit_sweep_displaced_rel(g, 0);
  lj_gc2_test_idle_reclaim_pause_after_jit_quiescence();
  assert(pthread_create(&reclaimer, NULL, idle_reclaim_main, &ctx) == 0);
  wait_for_idle_reclaim_pause(&ctx);

  /* This hook is immediately after the reclaimer's zero-active sample and
  ** immediately before its trace/mcode retired-slot release pass. A real
  ** BC_JLOOP entry attempt must remain interpreted while the owned gate is
  ** closed. Prototype-owned startins recovery must let the interpreter finish
  ** every iteration before the paused SMR writer is released. The scalar
  ** closed probe's displaced counter is the authoritative native-entry veto;
  ** the FFI/vmstate probe independently proves native execution before and
  ** after this artificial pause. */
  assert(gc2_smr_reclaiming_acq(g) != 0);
  assert(gc2_jit_phase_gate_acq(g) == 0);
  assert(!lj_gc2_jit_entry_open(g));
  gc2_jit_sweep_displaced_rel(g, 0);
  lua_pushvalue(L, jfuncf_idx);
  lua_pushinteger(L, 37);
  ljt_lua_pcall(L, 1, 1, "closed IDLE JFUNCF entry");
  assert(lua_tointeger(L, -1) == 112);
  lua_pop(L, 1);
  assert(gc2_jit_sweep_displaced_acq(g) != 0);

  gc2_jit_sweep_displaced_rel(g, 0);
  lua_pushvalue(L, loop_idx);
  lua_pushinteger(L, 1000);
  ljt_lua_pcall(L, 1, 2, "closed IDLE LOOP shadow");
  assert(lua_tointeger(L, -2) == 1000);
  assert(lua_tointeger(L, -1) == 499500);
  lua_pop(L, 2);
  assert(gc2_jit_sweep_displaced_acq(g) != 0);

  gc2_jit_sweep_displaced_rel(g, 0);
  lua_pushvalue(L, ret_idx);
  lua_pushinteger(L, 35);
  ljt_lua_pcall(L, 1, 1, "closed IDLE RET shadow");
  assert(lua_tointeger(L, -1) == 42);
  lua_pop(L, 1);
  assert(gc2_jit_sweep_displaced_acq(g) != 0);

  gc2_jit_sweep_displaced_rel(g, 0);
  lj_trace_test_force_startins_retry(1);
  lua_pushvalue(L, itern_idx);
  lua_pushvalue(L, itern_input_idx);
  ljt_lua_pcall(L, 1, 2, "closed IDLE ITERN shadow");
  assert(lua_tointeger(L, -2) == 5);
  assert(lua_tointeger(L, -1) == 165);
  lua_pop(L, 2);
  assert(gc2_jit_sweep_displaced_acq(g) != 0);
  assert(bc_op((BCIns)la_load32_acq((const uint32_t *)itern_patch.pc)) ==
	 BC_JLOOP);

  gc2_jit_sweep_displaced_rel(g, 0);
  lj_trace_test_force_startins_retry(1);
  lua_pushvalue(L, probe_idx);
  lua_pushinteger(L, 20000);
  ljt_lua_pcall(L, 1, 1, "closed IDLE reclaim entry");
  assert(lua_tonumber(L, -1) == 200010000.0);
  lua_pop(L, 1);
  assert(gc2_jit_sweep_displaced_acq(g) != 0);
  assert(la_load32_acq(&native_hits) == 0);
  assert(!lj_tg_any_jit_active(g));
  assert(gc2_jit_phase_gate_acq(g) == 0);
  assert(gc2_smr_reclaiming_acq(g) != 0);
  /* This recovery sidecar names a synthetic JLOOP with an unrelated trace
  ** number. Resolve the generic iterator while the collector remains parked. */
  lua_getglobal(L, "__idle_shadow_set_next");
  lua_getglobal(L, "idle_next_wrapper");
  ljt_lua_pcall(L, 1, 0, "set ITERN invalidation iterator");
  lua_getglobal(L, "__idle_shadow_itern");
  lua_getglobal(L, "idle_shadow_input");
  ljt_lua_pcall(L, 1, 2, "closed IDLE ITERN invalidation");
  assert(lua_tointeger(L, -2) == 5);
  assert(lua_tointeger(L, -1) == 165);
  lua_pop(L, 2);
  assert(bc_op((BCIns)la_load32_acq((const uint32_t *)itern_patch.pc)) ==
	 BC_ITERC);
  {
    LJGC2Lease body;
    GCtrace *T = lj_trace_published_lease(L2J(L), unrelated, &body);
    assert(T && trace_runnable_acq(T, unrelated));
    lj_gc2_lease_release(&body);
  }
  lua_getglobal(L, "__idle_shadow_set_next");
  lua_getglobal(L, "next");
  ljt_lua_pcall(L, 1, 0, "restore ITERN iterator");
  assert(lj_gc2_test_idle_reclaim_paused());
  lj_gc2_test_idle_reclaim_release();
  assert(pthread_join(reclaimer, NULL) == 0);
  assert(la_load32_acq(&ctx.done) != 0);
  assert(gc2_smr_reclaiming_acq(g) == 0);
  assert(gc2_jit_phase_gate_acq(g) != 0);
  lua_settop(L, cache_base);

  restore_patch(&loop_patch);
  restore_patch(&ret_patch);
  restore_patch(&itern_patch);

  /* Repeat the exact post-zero-sample entry race for a generic ITERL trace.
  ** The temporary denial may defer this mutator, but it must preserve every
  ** iteration and result while the foreign reclaimer makes bounded progress. */
  ctx.reclaimed = ~(uint32_t)0;
  ctx.done = 0;
  la_store32_rel(&native_hits, 0);
  gc2_jit_sweep_displaced_rel(g, 0);
  cache_base = lua_gettop(L);
  lua_getglobal(L, "__idle_reclaim_generic");
  generic_idx = lua_gettop(L);
  lua_getglobal(L, "generic_input");
  generic_input_idx = lua_gettop(L);
  assert(lua_isfunction(L, generic_idx));
  assert(lua_isnumber(L, generic_input_idx));
  lj_gc2_test_idle_reclaim_pause_after_jit_quiescence();
  assert(pthread_create(&reclaimer, NULL, idle_reclaim_main, &ctx) == 0);
  wait_for_idle_reclaim_pause(&ctx);
  lj_trace_test_force_startins_retry(1);
  lua_pushvalue(L, generic_idx);
  lua_pushvalue(L, generic_input_idx);
  ljt_lua_pcall(L, 1, 2, "closed IDLE generic-loop entry");
  assert(lua_tointeger(L, -2) == 5);
  assert(lua_tointeger(L, -1) == 165);
  lua_pop(L, 2);
  assert(gc2_jit_sweep_displaced_acq(g) != 0);
  assert(la_load32_acq(&native_hits) == 0);
  assert(!lj_tg_any_jit_active(g));
  assert(gc2_jit_phase_gate_acq(g) == 0);
  assert(gc2_smr_reclaiming_acq(g) != 0);
  lj_gc2_test_idle_reclaim_release();
  assert(pthread_join(reclaimer, NULL) == 0);
  assert(!lj_tg_any_jit_active(g));
  assert(la_load32_acq(&ctx.done) != 0);
  assert(gc2_smr_reclaiming_acq(g) == 0);
  assert(gc2_jit_phase_gate_acq(g) != 0);
  lua_settop(L, cache_base);

  lua_getglobal(L, "__idle_reclaim_probe");
  lua_pushinteger(L, 20000);
  ljt_lua_pcall(L, 1, 1, "reopened IDLE reclaim entry");
  lua_pop(L, 1);
  assert(la_load32_acq(&native_hits) != 0);

#if LJ_HASJIT && LJ_GC64 && defined(LJ_GC2_TEST_HELPERS)
  check_idle_read_generation(L);
#endif
  lua_close(L);
  check_first_attach_retirement();
  check_live_upvalue_invalidation(0, 0);
  check_live_upvalue_invalidation(1, 0);
  check_live_upvalue_invalidation(1, 1);
  check_scoped_flush(0);
  check_scoped_flush(1);
  puts("t-jit-idle-reclaim-entry OK: IDLE reclaim owns native-entry closure");
  return 0;
}
#else
int main(void)
{
  puts("t-jit-idle-reclaim-entry SKIP: native entry fixture is x64-only");
  return 0;
}
#endif
