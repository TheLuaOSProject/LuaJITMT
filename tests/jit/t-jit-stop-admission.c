/*
** Side publication must finish while a real IDLE reclaimer remains paused.
** Also retain ordinary RETRY event visibility on failed live-body validation.
*/

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"
#include "lj_atomic.h"
#include "lj_bc.h"
#include "lj_dispatch.h"
#include "lj_func.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_err.h"
#include "lj_jit.h"
#include "lj_obj.h"
#include "lj_safepoint.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "lj_trace.h"

#include "../lib/lua_fixture_helpers.h"

#if !defined(LJ_GC2_TEST_HELPERS) && !defined(LJ_TRACE_TEST_HELPERS)
#error "t-jit-stop-admission requires GC2 or trace test helpers"
#endif

/* Private fixture seam; deliberately not part of the runtime header API. */
LJ_FUNC void lj_trace_test_set_stop_hook(
  void (*hook)(jit_State *J, uint32_t stage));

typedef enum { RECLAIM, INVALIDATE_PARENT, DISABLE_ENGINE, GDB_FAILURE } StopAction;

typedef struct StopAdmissionCtx {
  global_State *g;
  GCproto *pt;
  GCtrace *parent;
  GCtrace *root;
  GCtrace *scratch;
  MCode *oldtarget;
  MCode *oldmctop;
  TraceNo traceno;
  TraceNo parentno;
  TraceNo rootno;
  TraceNo oldside;
  ExitNo exitno;
  uint32_t oldnchild;
  uint32_t stage;
  uint32_t fired;
  uint32_t reclaimer_done;
  uint32_t reclaimed;
  uint32_t abort_events;
  uint32_t stop_events;
  uint8_t oldflags;
  uint8_t oldcount;
  StopAction action;
  pthread_t reclaimer;
} StopAdmissionCtx;

static StopAdmissionCtx *active_ctx;

#ifdef LUAJIT_USE_GDBJIT
static int fail_gdb_alloc;
static int failed_gdb_allocs;

/* The optional GDB entry uses a nonthrowing allocation after checkpoint 4. */
LJ_FUNC void *__real_lj_mem_new_nothrow(lua_State *L, GCSize size);
void *__wrap_lj_mem_new_nothrow(lua_State *L, GCSize size)
{
  if (fail_gdb_alloc) {
    fail_gdb_alloc = 0;
    failed_gdb_allocs++;
    return NULL;
  }
  return __real_lj_mem_new_nothrow(L, size);
}
#endif

static void *reclaim_main(void *arg)
{
  StopAdmissionCtx *ctx = (StopAdmissionCtx *)arg;
  ctx->reclaimed = lj_gc2_reclaim_retired(
    ctx->g, lj_gc2_retire_epoch(ctx->g) + 1u);
  la_store32_rel(&ctx->reclaimer_done, 1);
  return NULL;
}

static void wait_for_reclaimer(StopAdmissionCtx *ctx)
{
  struct timespec delay = { 0, 1000000 };
  unsigned i;
  for (i = 0; i < 5000; i++) {
    if (lj_gc2_test_idle_reclaim_paused())
      return;
    assert(la_load32_acq(&ctx->reclaimer_done) == 0);
    nanosleep(&delay, NULL);
  }
  assert(!"real IDLE reclaimer did not reach the pause hook");
}

static int trace_event(lua_State *L)
{
  StopAdmissionCtx *ctx = active_ctx;
  const char *event = lua_tostring(L, 1);
  TraceNo tr = (TraceNo)lua_tointeger(L, 2);
  if (!ctx || !ctx->fired || tr != ctx->traceno)
    return 0;
  assert(lj_jit_token_held_l(L, L2J(L)));
  assert(gc2_smr_readers_acq(G(L)) == 0);
  if (strcmp(event, "abort") == 0) {
    assert(lua_tointeger(L, 5) == LJ_TRERR_RETRY);
    assert(L2J(L)->cur.traceno == tr);
    /* Abort IR stays inspectable even though the assembler scratch was retired. */
    assert(L2J(L)->cur.nins > REF_FIRST);
    ctx->abort_events++;
  } else if (strcmp(event, "stop") == 0) {
    assert(trace_runnable_acq(traceref_safe(L2J(L), tr), tr));
    ctx->stop_events++;
  }
  return 0;
}

static void stop_checkpoint(jit_State *J, uint32_t stage)
{
  StopAdmissionCtx *ctx = active_ctx;
  SnapShot *snap;
  if (!ctx || ctx->fired || bc_op(J->cur.startins) != BC_JMP ||
      trace_startpt_acq(&J->cur) != ctx->pt)
    return;
  if (stage == 1) {
    ctx->traceno = J->cur.traceno;
    ctx->scratch = J->curfinal;
    ctx->oldmctop = J->mctop;
    assert(ctx->traceno != 0 && ctx->scratch != NULL);
    ctx->parentno = J->parent;
    ctx->rootno = J->cur.root;
    ctx->exitno = J->exitno;
    assert(ctx->parentno != 0 && ctx->rootno != 0);
    ctx->parent = traceref_safe(J, ctx->parentno);
    ctx->root = traceref_safe(J, ctx->rootno);
    assert(trace_runnable_acq(ctx->parent, ctx->parentno));
    assert(trace_runnable_acq(ctx->root, ctx->rootno));
    assert(ctx->exitno < trace_nsnap_acq(ctx->parent));
    snap = &trace_snap_acq(ctx->parent)[ctx->exitno];
    ctx->oldtarget = trace_exittarget_acq(ctx->parent, ctx->exitno);
    ctx->oldcount = snap_count_acq(snap);
    ctx->oldside = trace_nextside_acq(ctx->root);
    ctx->oldnchild = trace_nchild_acq(ctx->root);
  }
  if (stage != ctx->stage)
    return;
  assert(lj_jit_token_held(J));
  assert(gc2_smr_readers_acq(ctx->g) == 0);
  ctx->fired = 1;
#ifdef LUAJIT_USE_GDBJIT
  if (ctx->action == GDB_FAILURE) {
    assert(stage == 4);
    fail_gdb_alloc = 1;
    return;
  }
#endif
  if (ctx->action == DISABLE_ENGINE) {
    assert(luaJIT_setmode(J->L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF));
    assert(!(jit_flags_acq(J) & JIT_F_ON));
    return;
  }
  if (ctx->action == INVALIDATE_PARENT) {
    assert(stage == 1);
    ctx->oldflags = la_load8_acq(&ctx->parent->unused1);
    la_store8_rel(&ctx->parent->unused1,
                 ctx->oldflags | TRACE_ENTRY_INVALIDATED);
    return;
  }
  assert(gc2_phase_acq(ctx->g) == LJ_GC2_IDLE);
  lj_gc2_test_idle_reclaim_pause_after_jit_quiescence();
  assert(pthread_create(&ctx->reclaimer, NULL, reclaim_main, ctx) == 0);
  wait_for_reclaimer(ctx);
  assert(gc2_smr_reclaiming_acq(ctx->g) == LJ_GC2_SMR_META_EXCLUSIVE);
  assert(gc2_jit_phase_gate_acq(ctx->g) == 0);
  assert(lj_jit_token_held(J));
}

static void call_probe(lua_State *L, int function_index, int flag)
{
  lua_pushvalue(L, function_index);
  lua_pushinteger(L, 80);
  lua_pushboolean(L, flag);
  ljt_lua_pcall(L, 2, 1, "side publication probe");
  assert(lua_tointeger(L, -1) == (flag ? 9720 : 3240));
  lua_pop(L, 1);
}

static void run_case(uint32_t stage, StopAction action)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  jit_State *J = L2J(L);
  StopAdmissionCtx ctx;
  GCtrace *child;
  SnapShot *snap;
  int probe, i;
  memset(&ctx, 0, sizeof(ctx));
  ctx.g = g;
  ctx.stage = stage;
  ctx.action = action;
  lua_gc(L, LUA_GCSTOP, 0);
  lua_pushcfunction(L, trace_event);
  lua_setglobal(L, "stop_admission_event");
  ljt_lua_dostring(L,
    "jit.flush()\n"
    "jit.opt.start('hotloop=1', 'hotexit=1')\n"
    "jit.attach(stop_admission_event, 'trace')\n");
  ljt_lua_loadstring(L,
    "return function(n, flag)\n"
    "  local s = 0\n"
    "  for i = 1, n do\n"
    "    if flag then s = s + i * 3 else s = s + i end\n"
    "  end\n"
    "  return s\n"
    "end\n");
  ljt_lua_pcall(L, 0, 1, "load side probe");
  probe = lua_gettop(L);
  ctx.pt = funcproto(funcV(L->top - 1));
  for (i = 0; i < 8; i++)
    call_probe(L, probe, 0);
  assert(proto_trace_acq(ctx.pt) != 0);
  assert(gc2_smr_readers_acq(g) == 0);
  active_ctx = &ctx;
  lj_trace_test_set_stop_hook(stop_checkpoint);
  lj_trace_test_reset_retire_publish_calls();
  alarm(15);
  call_probe(L, probe, 1);
#ifdef LUAJIT_USE_GDBJIT
  if (stage == 4)
    assert(failed_gdb_allocs == 1 && fail_gdb_alloc == 0);
#endif
  lj_trace_test_set_stop_hook(NULL);
  assert(ctx.fired && "probe never reached authentic side publication");
  assert(jit_token_acq(g) == 0);
  assert(J->curfinal == NULL && J->cur.traceno == 0);
  assert(lj_trace_state_load(J) == LJ_TRACE_IDLE);
  assert(gc2_smr_readers_acq(g) == 0);
  if (action == RECLAIM) {
    /* Completion and token release precede the fixture's reclaimer release. */
    assert(lj_gc2_test_idle_reclaim_paused());
    assert(la_load32_acq(&ctx.reclaimer_done) == 0);
    assert(gc2_smr_reclaiming_acq(g) == LJ_GC2_SMR_META_EXCLUSIVE);
  }
  /* The paused fixture owner cannot reclaim while these assertions inspect
  ** exact captured objects; token acquisition independently proves release. */
  assert(lj_jit_token_try_l(L, J));
  child = traceref_safe(J, ctx.traceno);
  snap = &trace_snap_acq(ctx.parent)[ctx.exitno];
  if (stage == 1 || (action == DISABLE_ENGINE && stage == 2)) {
    assert(child == NULL);
    assert(J->mctop == ctx.oldmctop);
    assert(trace_retired_unpublished_acq(ctx.scratch));
    assert(trace_retired_link_listed_acq(ctx.scratch));
    assert(lj_trace_test_retire_publish_calls() != 0);
    assert(trace_nextside_acq(ctx.root) == ctx.oldside);
    assert(trace_nchild_acq(ctx.root) == ctx.oldnchild);
    assert(trace_exittarget_acq(ctx.parent, ctx.exitno) == ctx.oldtarget);
    assert(snap_count_acq(snap) == ctx.oldcount);
    assert(ctx.stop_events == 0);
    if (action != RECLAIM)
      assert(ctx.abort_events == 1);  /* Ordinary RETRY stays observable. */
    if (action == INVALIDATE_PARENT)
      la_store8_rel(&ctx.parent->unused1, ctx.oldflags);
  } else {
    TraceNo tr = trace_nextside_acq(ctx.root);
    uint32_t linked = 0, children = trace_nchild_acq(ctx.root);
    assert(trace_runnable_acq(child, ctx.traceno));
    assert(trace_root_acq(child) == ctx.rootno);
    /* The caller can add another side trace after this one succeeds. */
    while (tr != ctx.traceno) {
      GCtrace *side = traceref_safe(J, tr);
      assert(tr && linked++ < children && trace_runnable_acq(side, tr));
      tr = trace_nextside_acq(side);
    }
    assert(trace_nextside_acq(child) == ctx.oldside);
    assert(children >= ctx.oldnchild + 1);
    assert(trace_exittarget_acq(ctx.parent, ctx.exitno) == trace_mcode_acq(child));
    assert(snap_count_acq(snap) == SNAPCOUNT_DONE);
    if (action == DISABLE_ENGINE)
      assert(ctx.stop_events == 1 && ctx.abort_events == 0);
#ifdef LUAJIT_USE_GDBJIT
    if (stage == 4) {
      assert(trace_gdbjit_entry_acq(child) == NULL);
      assert(ctx.stop_events == 1 && ctx.abort_events == 0);
    }
#endif
  }
  lj_jit_token_release_l(L, J);
  if (action == RECLAIM) {
    lj_gc2_test_idle_reclaim_release();
    assert(pthread_join(ctx.reclaimer, NULL) == 0);
    assert(la_load32_acq(&ctx.reclaimer_done) != 0);
    assert(gc2_smr_reclaiming_acq(g) == LJ_GC2_SMR_OPEN);
  }
  alarm(0);
  active_ctx = NULL;
  if (action == DISABLE_ENGINE)
    assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_ON));
  for (i = 0; i < 8; i++)
    call_probe(L, probe, 1);
  lua_close(L);
  printf("side publication stage=%u action=%d OK\n", stage, action);
}

#if LJ_DISPATCH_TG_ONLY
typedef struct FirstRootCtx {
  lua_State *peer;
  GCproto *pt;
  MCode *oldmctop;
  TraceNo traceno;
  uint32_t stage;
  uint32_t paused;
  uint32_t resume;
} FirstRootCtx;

static FirstRootCtx *first_root_ctx;

static void first_root_checkpoint(jit_State *J, uint32_t stage)
{
  FirstRootCtx *ctx = first_root_ctx;
  if (ctx->pt != trace_startpt_acq(&J->cur) ||
      la_load32_acq(&ctx->paused))
    return;
  if (stage == 5) {
    ctx->traceno = J->cur.traceno;
    ctx->oldmctop = J->mctop;
  }
  if (stage != ctx->stage)
    return;
  assert(lj_jit_token_held_l(ctx->peer, J));
  assert(ctx->traceno != 0);
  la_store32_rel(&ctx->paused, 1);
  /* Stay outside native parking so this participant cannot contribute an
  ** EXIT_TRACES acknowledgement until the test explicitly releases it. */
  while (!la_load32_acq(&ctx->resume))
    sched_yield();
}

static void *record_first_root(void *arg)
{
  FirstRootCtx *ctx = (FirstRootCtx *)arg;
  assert(lj_threading_attach(ctx->peer));
  lua_pushinteger(ctx->peer, 80);
  ljt_lua_pcall(ctx->peer, 1, 1, "record first root on a managed peer");
  assert(lua_tointeger(ctx->peer, -1) == 3240);
  lj_threading_detach(ctx->peer, 1);
  return NULL;
}

static void *resume_first_root_when_waiting(void *arg)
{
  FirstRootCtx *ctx = (FirstRootCtx *)arg;
  global_State *g = G(ctx->peer);
  while (!(la_load32_acq(&g->jit_owner_wait_seq) & 1u))
    (void)lj_thr_retry_yield(NULL);
  la_store32_rel(&ctx->resume, 1);
  return NULL;
}

static void run_first_root_case(uint32_t stage)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  jit_State *J = L2J(L);
  FirstRootCtx ctx = {0};
  pthread_t recorder, releaser;
  uint32_t owner;
  uint64_t epoch, retired;
  int i;
  const int func = LUAJIT_MODE_FUNC;

  ctx.stage = stage;
  lua_gc(L, LUA_GCSTOP, 0);
  ljt_lua_dostring(L,
    "jit.opt.start('hotloop=1', 'hotexit=1000')\n"
    "local function sum(n)\n"
    "  local s = 0; for i = 1, n do s = s + i end; return s\n"
    "end\n"
    "return sum, function(x) return x + 1 end");
  ctx.pt = funcproto(funcV(L->base));
  ctx.peer = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, ctx.peer, 1);
  first_root_ctx = &ctx;
  lj_trace_test_set_stop_hook(first_root_checkpoint);
  alarm(15);
  assert(pthread_create(&recorder, NULL, record_first_root, &ctx) == 0);
  while (!la_load32_acq(&ctx.paused))
    (void)lj_thr_retry_yield(L);
  owner = jit_token_acq(g);
  assert(owner != 0 && jit_owner_l_acq(J) == ctx.peer);
  assert(proto_trace_acq(ctx.pt) == 0);
  assert((proto_jit_control_acq(ctx.pt) & PROTO_TRACE_PUBLISHING) ==
	 (stage == 3 ? PROTO_TRACE_PUBLISHING : 0));
  if (stage == 3) {
    GCtrace *T = traceref_safe(J, ctx.traceno);
    assert(T && trace_startpt_acq(T) == ctx.pt);
  } else {
    assert((uintptr_t)gcref_acq(*traceslot_ref_acq(J, ctx.traceno)) ==
	   LJ_TRACE_PENDING);
  }
  epoch = gc2_hs_epoch_acq(g);
  retired = gc2_jit_scoped_slots_retired_acq(g);

  assert(luaJIT_setmode(L, 2, func | LUAJIT_MODE_FLUSH));
  assert(luaJIT_setmode(L, 2, func | LUAJIT_MODE_OFF));
  assert(proto_jit_disabled_acq(funcproto(funcV(L->base + 1))));
  assert(jit_token_acq(g) == owner && gc2_hs_epoch_acq(g) == epoch);

  if (stage == 5) {
    /* The off CAS precedes the recorder's publication CAS. The pending
    ** number remains private and the paused peer is still the token owner. */
    assert(luaJIT_setmode(L, 1, func | LUAJIT_MODE_FLUSH));
    assert(luaJIT_setmode(L, 1, func | LUAJIT_MODE_OFF));
    assert(proto_jit_disabled_acq(ctx.pt));
    assert(jit_token_acq(g) == owner && gc2_hs_epoch_acq(g) == epoch);
    assert(!(la_load32_acq(&g->jit_owner_wait_seq) & 1u));
    la_store32_rel(&ctx.resume, 1);
  } else {
    /* A body already published in the directory needs ordinary retirement
    ** even while its root anchor has yet to be published. */
    assert(pthread_create(&releaser, NULL, resume_first_root_when_waiting,
			  &ctx) == 0);
    assert(luaJIT_setmode(L, 1, func | LUAJIT_MODE_OFF));
    assert(pthread_join(releaser, NULL) == 0);
  }
  lj_native_enter(L2TG(L));
  assert(pthread_join(recorder, NULL) == 0);
  (void)lj_native_leave(L);
  lj_trace_test_set_stop_hook(NULL);
  first_root_ctx = NULL;
  assert(proto_jit_disabled_acq(ctx.pt));
  assert(proto_trace_acq(ctx.pt) == 0);
  assert((proto_jit_control_acq(ctx.pt) & PROTO_TRACE_PUBLISHING) == 0);
  assert(gc2_jit_scoped_slots_retired_acq(g) == retired + (stage == 3));
  if (stage == 5) assert(J->mctop == ctx.oldmctop);

  assert(luaJIT_setmode(L, 1, func | LUAJIT_MODE_ON));
  for (i = 0; i < 8; i++) {
    lua_pushvalue(L, 1);
    lua_pushinteger(L, 80);
    ljt_lua_pcall(L, 1, 1, "run a re-enabled root");
    assert(lua_tointeger(L, -1) == 3240);
    lua_pop(L, 1);
  }
  assert(proto_trace_acq(ctx.pt) != 0);
  lua_close(L);
  alarm(0);
  printf("first-root publication stage=%u OK\n", stage);
}
#endif

int main(void)
{
  run_case(1, RECLAIM);  /* Reclaimer wins before admission. */
  run_case(2, RECLAIM);  /* After admission, before trace_save(). */
  run_case(3, RECLAIM);  /* After trace_save(), before parent linking. */
  run_case(1, INVALIDATE_PARENT);  /* Preserve the ordinary abort event. */
#if LJ_DISPATCH_TG_ONLY
  run_case(2, DISABLE_ENGINE);  /* The recorder can still roll back. */
  run_case(3, DISABLE_ENGINE);  /* Finish linking committed machine code. */
  run_first_root_case(5);  /* Cold disable wins before the first-root claim. */
  run_first_root_case(3);  /* Published body requires the token and retirement. */
#endif
#ifdef LUAJIT_USE_GDBJIT
  run_case(4, GDB_FAILURE);  /* The linked trace remains published. */
#endif
  puts("t-jit-stop-admission OK");
  return 0;
}
