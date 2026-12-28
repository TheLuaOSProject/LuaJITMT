/*
** Focused public threading.spawn native STOPREQ handling fixture.
*/

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include "../lib/test_sleep.h"
#include "../lib/lua_fixture_helpers.h"
#include "../lib/tg_stopreq_fixture_helpers.h"

#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_arena.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_safepoint.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "lj_vm.h"

typedef struct SpawnStopReqCtx {
  global_State *g;
  TGState *tg;
  uint32_t saw_native;
  uint32_t published;
  int err;
} SpawnStopReqCtx;

static TGState *pause_tg;
static uint32_t pause_spawn_create;
static int pause_after_ready;
static uint32_t pause_seen;
static uint32_t pause_release;
static uint32_t child_ran;
static uint32_t worker_cpcall_seen;
static uint32_t fail_spawn_create;
static uint32_t block_unstarted_fini;
static uint32_t blocked_unstarted_fini_calls;
static uint32_t retried_unstarted_fini;
static uint32_t failed_spawn_arguments;
static uint32_t fail_child_stack;
static uint32_t child_stack_moves;
static uint32_t hold_released_child;
static uint32_t released_child_paused;
static TGState *blocked_unstarted_tg;
static pthread_t fixture_main_thread;


extern int __real_pthread_create(pthread_t *thread,
				 const pthread_attr_t *attr,
				 void *(*start_routine)(void *), void *arg);
extern int __real_lj_vm_cpcall(lua_State *L, lua_CFunction func, void *ud,
			       lua_CPFunction cp);
extern int __real_lj_tg_fini_thread(global_State *g, TGState *tg);
extern void *__real_lj_arena_allocd_grow_foreign(LJArenaAllocD *src,
	LJArenaAllocD *dst, void *ptr, size_t osize, size_t nsize);
extern void __real_lj_state_stack_pubrange(lua_State *L, lua_State *target);

void __wrap_lj_state_stack_pubrange(lua_State *L, lua_State *target)
{
  if (la_load32_acq(&hold_released_child) &&
      !pthread_equal(pthread_self(), fixture_main_thread)) {
    GCudata *ud = lj_tg_load_thread_ud(lj_thr_get_tg());
    LJThread *th = ud ? (LJThread *)uddata(ud) : NULL;
    if (th && la_load32_acq(&th->state) == LJ_THREAD_RUNNING) {
      /* An ordinary small call uses the original stack. */
      assert(lj_arena_owner_acq(lj_arena_of(tvref(L->stack))) ==
	     lj_tg_tid_acq(G(L)->main_tg));
      /* The child has accepted the parent's release but has not called the
      ** Lua function yet. Only a parent that returned from spawn can let
      ** this worker continue. Bound the old two-way wait for diagnostics. */
      int i;
      la_store32_rel(&released_child_paused, 1);
      for (i = 0; i < 3000 && la_load32_acq(&hold_released_child); i++)
	sleep_ns(1000000L);
      assert(!la_load32_acq(&hold_released_child));
    }
  }
  __real_lj_state_stack_pubrange(L, target);
}

void *__wrap_lj_arena_allocd_grow_foreign(LJArenaAllocD *src,
	LJArenaAllocD *dst, void *ptr, size_t osize, size_t nsize)
{
  TGState *tg = lj_thr_get_tg();
  lua_State *L = tg ? lj_tg_load_thread_L(tg) : NULL;
  if (L && L == lj_tg_load_cur_L(tg) && ptr == tvref(L->stack) &&
      !pthread_equal(pthread_self(), fixture_main_thread)) {
    assert(L->tg_hint == tg && lj_tg_owns_state_acq(tg, L));
    assert(dst == &tg->allocd && src != dst && nsize > osize);
    la_add32_rlx(&child_stack_moves, 1);
    if (la_xchg32_acqrel(&fail_child_stack, 0))
      return NULL;
  }
  return __real_lj_arena_allocd_grow_foreign(src, dst, ptr, osize, nsize);
}

int __wrap_lj_tg_fini_thread(global_State *g, TGState *tg)
{
  uint32_t remaining = la_load32_acq(&block_unstarted_fini);
  while (remaining != 0) {
    uint32_t expect = remaining;
    if (la_cas32(&block_unstarted_fini, &expect, remaining - 1u,
		 LA_ACQ_REL, LA_ACQ)) {
      if (blocked_unstarted_tg)
	assert(blocked_unstarted_tg == tg);
      else
	blocked_unstarted_tg = tg;
      la_add32_rlx(&blocked_unstarted_fini_calls, 1);
      /* Model the checked finalizer's real BLOCKED publication. The linker
      ** wrapper bypasses its LIVE/RETRY -> BUSY -> RETRY state machine. */
      lj_tg_fini_state_rel(tg, TG_FINI_RETRY);
      return 0;
    }
    remaining = expect;
  }
  if (tg == blocked_unstarted_tg)
    la_store32_rel(&retried_unstarted_fini, 1);
  return __real_lj_tg_fini_thread(g, tg);
}

int __wrap_lj_vm_cpcall(lua_State *L, lua_CFunction func, void *ud,
			lua_CPFunction cp)
{
  global_State *g = G(L);
  if (L != mainthread_acq(g) &&
      !pthread_equal(pthread_self(), fixture_main_thread)) {
    TGState *tg = lj_thr_get_tg();
    uint32_t owner = lj_state_owner_acq(L);
    assert(tg != NULL);
    assert(tg->gl == g);
    assert(lj_thr_id_is_owner(owner));
    assert(owner == lj_tg_tid_acq(tg));
    assert(lj_tg_find_owner(g, owner) == tg);
    assert(lj_tg_load_cur_L(tg) == L);
    assert(lj_tg_load_thread_L(tg) == L);
    la_add32_rlx(&worker_cpcall_seen, 1);
  }
  return __real_lj_vm_cpcall(L, func, ud, cp);
}

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
			  void *(*start_routine)(void *), void *arg)
{
  uint32_t expect = 1;
  if (la_cas32(&fail_spawn_create, &expect, 0, LA_ACQ_REL, LA_ACQ)) {
    LJThread *th = (LJThread *)arg;
    lua_State *child = lj_thread_state_load_acq(th);
    assert(child != NULL);
    assert(lj_thread_start_roots_acq(th));
    failed_spawn_arguments = lj_thread_start_root_count_acq(th);
    return EAGAIN;
  }
  expect = 1;
  if (pause_tg != NULL && lj_tg_in_native_acq(pause_tg) &&
      la_cas32(&pause_spawn_create, &expect, 2, LA_ACQ_REL, LA_ACQ)) {
    if (pause_after_ready) {
      LJThread *th = (LJThread *)arg;
      int i;
      assert(__real_pthread_create(thread, attr, start_routine, arg) == 0);
      for (i = 0; i < 3000 &&
	   la_load32_acq(&th->state) == LJ_THREAD_STARTING; i++)
	sleep_ns(1000000L);
      assert(la_load32_acq(&th->state) == LJ_THREAD_READY);
    }
    la_store32_rel(&pause_seen, 1);
    while (la_load32_acq(&pause_release) == 0)
      sleep_ns(100000L);
    la_store32_rel(&pause_seen, 0);
    if (pause_after_ready)
      return 0;
  }
  return __real_pthread_create(thread, attr, start_routine, arg);
}

static void *publish_stopreq_while_paused(void *arg)
{
  SpawnStopReqCtx *ctx = (SpawnStopReqCtx *)arg;
  int i;
  for (i = 0; i < 1000; i++) {
    if (la_load32_acq(&pause_seen) != 0 && lj_tg_in_native_acq(ctx->tg)) {
      la_store32_rel(&ctx->saw_native, 1);
      break;
    }
    sleep_ns(100000L);
  }
  if (la_load32_acq(&ctx->saw_native) == 0) {
    ctx->err = 1;
    la_store32_rel(&pause_release, 1);
    return NULL;
  }
  if (lj_safepoint_handshake(ctx->g, LJ_GC2_HS_STOPREQ) == 0)
    ctx->err = 2;
  la_store32_rel(&ctx->published, 1);
  la_store32_rel(&pause_release, 1);
  return NULL;
}

static int child_marker(lua_State *L)
{
  UNUSED(L);
  la_store32_rel(&child_ran, 1);
  lua_pushliteral(L, "ran");
  return 1;
}

static void require_threading(lua_State *L)
{
  lua_getglobal(L, "require");
  lua_pushliteral(L, "threading");
  assert(lua_pcall(L, 1, 1, 0) == LUA_OK);
  assert(lua_istable(L, -1));
}

static uint32_t start_active_gc_cycle(lua_State *L)
{
  global_State *g = G(L);
  int i;
  assert(luaL_dostring(L, "jit.off()") == LUA_OK);
  lua_gc(L, LUA_GCCOLLECT, 0);
  assert(luaL_dostring(L,
    "local hold = {}\n"
    "for i=1,2000 do hold[i] = { i, tostring(i), i % 17 } end\n"
    "_G.__spawn_gc_hold = hold\n") == LUA_OK);
  lua_gc(L, LUA_GCRESTART, 0);
  g->gc.stepmul = 1;
  g->gc.threshold = 0;
  for (i = 0; i < 1000 && gc2_phase_acq(g) == LJ_GC2_IDLE; i++)
    lj_gc_step(L);
  assert(g->gc.state == GCSpause);  /* Legacy state is compatibility-only. */
  assert(gc2_phase_acq(g) != LJ_GC2_IDLE);
  g->gc.threshold = LJ_MAX_MEM;
  return gc2_cycle_acq(g);
}

static void test_spawn_returns_after_release(void)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  int i;
  la_store32_rel(&released_child_paused, 0);
  la_store32_rel(&hold_released_child, 1);
  ljt_lua_dostring(L,
    "child = require('threading').spawn(function(x) return x.v end, {v=42})");
  for (i = 0; i < 3000 && !la_load32_acq(&released_child_paused); i++)
    sleep_ns(1000000L);
  assert(la_load32_acq(&released_child_paused));
  ljt_lua_dostring(L,
    "assert(child:running())\n"
    "local ok, why = child:join(0)\n"
    "assert(ok == nil and why == 'timeout')\n");
  la_store32_rel(&hold_released_child, 0);
  ljt_lua_dostring(L,
    "local ok, n = child:join(5)\n"
    "assert(ok and n == 42 and not child:running())\n");
  lua_close(L);
}

static void test_sticky_stopreq_spawn_ok(void)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  TGState *tg = L2TG(L);
  uint32_t seen0 = la_load32_acq(&worker_cpcall_seen);
  static const char script[] =
    "local threading = require('threading')\n"
    "local th = threading.spawn(function() return 41 end)\n"
    "local ok, v = th:join()\n"
    "assert(ok == true and v == 41)\n";

  assert(tg != NULL);
  ljt_tg_set_stopreq(tg);
  assert(luaL_loadbuffer(L, script, sizeof(script) - 1, "sticky-spawn") ==
	 LUA_OK);
  assert(lua_pcall(L, 0, 0, 0) == LUA_OK);
  assert(la_load32_acq(&worker_cpcall_seen) > seen0);
  assert(ljt_tg_has_stopreq(tg));
  ljt_tg_clear_stopreq(tg);
  lua_close(L);
}

static void test_fresh_stopreq_aborts_before_child_runs(int after_ready)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  TGState *tg = L2TG(L);
  SpawnStopReqCtx ctx;
  pthread_t thread;
  int err, rc;

  assert(tg != NULL);
  memset(&ctx, 0, sizeof(ctx));
  ctx.g = g;
  ctx.tg = tg;
  pause_tg = tg;
  pause_after_ready = after_ready;
  la_store32_rel(&pause_spawn_create, 0);
  la_store32_rel(&pause_seen, 0);
  la_store32_rel(&pause_release, 0);
  la_store32_rel(&child_ran, 0);

  require_threading(L);
  lua_getfield(L, -1, "spawn");
  lua_pushcfunction(L, child_marker);

  err = pthread_create(&thread, NULL, publish_stopreq_while_paused, &ctx);
  assert(err == 0);
  la_store32_rel(&pause_spawn_create, 1);
  rc = lua_pcall(L, 1, 1, 0);
  err = pthread_join(thread, NULL);
  assert(err == 0);

  assert(ctx.err == 0);
  assert(la_load32_acq(&ctx.saw_native) == 1);
  assert(la_load32_acq(&ctx.published) == 1);
  assert(rc != LUA_OK);
  assert(lua_tostring(L, -1) != NULL);
  assert(strstr(lua_tostring(L, -1), "thread interrupted: VM shutdown") !=
	 NULL);
  assert(la_load32_acq(&child_ran) == 0);
  assert(lj_tg_in_native_acq(tg) == 0);
  assert(ljt_tg_has_stopreq(tg));
  assert(mt_live_acq(g) == 0);
  assert(la_load32_acq(&pause_seen) == 0);
  ljt_tg_clear_stopreq(tg);
  pause_tg = NULL;
  lua_close(L);
}

static void test_spawn_preserves_active_gc_cycle(void)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  uint32_t cycle;
  uint64_t aborts;
  static const char script[] =
    "local threading = require('threading')\n"
    "local th = threading.spawn(function() return true end)\n"
    "local ok, v = th:join(5)\n"
    "assert(ok == true and v == true)\n";

  require_threading(L);
  lua_pop(L, 1);
  cycle = start_active_gc_cycle(L);
  aborts = gc2_preserve_abort_to_idle_acq(g);
  assert(luaL_loadbuffer(L, script, sizeof(script) - 1, "spawn-active-gc") ==
	 LUA_OK);
  assert(lua_pcall(L, 0, 0, 0) == LUA_OK);
  /* Background GC2 may advance or complete this cycle while the child runs,
  ** but spawn must not replace it with a new collection cycle. */
  assert(gc2_cycle_acq(g) == cycle);
  assert(gc2_preserve_abort_to_idle_acq(g) == aborts);

  g->gc.stepmul = 200;
  g->gc.threshold = 0;
  lua_gc(L, LUA_GCCOLLECT, 0);
  assert(g->gc.state == GCSpause);
  assert(gc2_phase_acq(g) == LJ_GC2_IDLE);
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_close(L);
}

static void test_spawn_allocation_progress(int generational)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  uint64_t completed, aborts;
  assert(lj_gc2_workers_count(g) == 0);
  lj_gc2_set_generational(g, generational);
  ljt_lua_dostring(L,
    "local th = require('threading')\n"
    "local function worker(value) return value, nil, value end\n"
    "local payload = {42}\n"
    "function churn()\n"
    "  for i=1,128 do\n"
    "    local job = th.spawn(worker, payload)\n"
    "    local ok, a, hole, b = job:join()\n"
    "    assert(ok and a == payload and b == a and hole == nil)\n"
    "    if i == 1 then retained = job end\n"
    "  end\n"
    "  local ok, a, hole, b = retained:join(0)\n"
    "  assert(ok and a == payload and b[1] == 42 and hole == nil)\n"
    "end");
  lua_gc(L, LUA_GCCOLLECT, 0);
  completed = gc2_sweep_to_idle_acq(g);
  aborts = gc2_preserve_abort_to_idle_acq(g);
  /* With no other allocation loop, starting each child used to abandon
  ** the preceding MARK before it could ever reach physical collection. */
  ljt_lua_dostring(L, "churn()");
  assert(gc2_sweep_to_idle_acq(g) > completed);
  assert(gc2_preserve_abort_to_idle_acq(g) == aborts);
  lua_close(L);
}

static void churn_main_allocator_after_failed_spawn(lua_State *L)
{
  int i, j;
  lua_settop(L, 0);
  for (i = 0; i < 128; i++) {
    lua_createtable(L, 64, 0);
    for (j = 1; j <= 64; j++) {
      lua_pushinteger(L, i * 64 + j);
      lua_rawseti(L, -2, j);
    }
    lua_pop(L, 1);
    if ((i & 15) == 15)
      lua_gc(L, LUA_GCSTEP, 1);
  }
  lua_gc(L, LUA_GCCOLLECT, 0);
}

static void run_create_failure_retry_case(uint32_t nargs, uint32_t blocks)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  uint32_t i;
  int rc;

  require_threading(L);
  assert(lua_checkstack(L, (int)nargs + 4));
  lua_getfield(L, -1, "spawn");
  lua_pushcfunction(L, child_marker);
  for (i = 0; i < nargs; i++)
    lua_pushinteger(L, (lua_Integer)i);
  blocked_unstarted_tg = NULL;
  failed_spawn_arguments = 0;
  la_store32_rel(&blocked_unstarted_fini_calls, 0);
  la_store32_rel(&retried_unstarted_fini, 0);
  /* The first veto is spawn error cleanup. With two blocks, lua_close's
  ** all-userdata finalization also vetoes and the joined-worker live-root
  ** drain must own the third try; with one, finalization closes the live node. */
  assert(blocks == 1 || blocks == 2);
  la_store32_rel(&block_unstarted_fini, blocks);
  la_store32_rel(&fail_spawn_create, 1);
  rc = lua_pcall(L, (int)nargs + 1, 1, 0);
  assert(rc != LUA_OK);
  assert(lua_tostring(L, -1) != NULL);
  assert(failed_spawn_arguments == nargs + 1u);
  assert(la_load32_acq(&fail_spawn_create) == 0);
  assert(la_load32_acq(&block_unstarted_fini) == blocks - 1u);
  assert(la_load32_acq(&blocked_unstarted_fini_calls) == 1);
  assert(la_load32_acq(&retried_unstarted_fini) == 0);
  assert(blocked_unstarted_tg != NULL);
  assert(la_load32_acq(&g->threading_live_count) == 1);

  /* The parent still owns the initial stack and the argument vector when
  ** pthread_create fails. Exercise both small and huge startup allocations. */
  churn_main_allocator_after_failed_spawn(L);
  lua_close(L);
  assert(la_load32_acq(&block_unstarted_fini) == 0);
  assert(la_load32_acq(&blocked_unstarted_fini_calls) == blocks);
  assert(la_load32_acq(&retried_unstarted_fini) == 1);
  blocked_unstarted_tg = NULL;
}

static void test_child_initializes_its_stack(void)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  uint32_t moves = la_load32_acq(&child_stack_moves);
  int rc;
  require_threading(L);
  lua_getfield(L, -1, "spawn");
  lua_pushcfunction(L, child_marker);
  assert(lua_checkstack(L, 128));
  lua_settop(L, lua_gettop(L) + 128);
  la_store32_rel(&fail_child_stack, 1);
  rc = lua_pcall(L, 129, 1, 0);
  assert(rc == LUA_ERRMEM);
  assert(la_load32_acq(&child_stack_moves) == moves + 1u);
  assert(mt_live_acq(G(L)) == 0);
  lua_settop(L, 0);
  ljt_lua_dostring(L,
    "local th = require('threading')\n"
    "assert(th.gcworkers(2) == 0)\n"
    "local args = {}\n"
    "for i=1,3000 do args[i] = {i} end\n"
    "local worker = th.spawn(function(...)\n"
    "  local a = {...}; assert(#a == 3000)\n"
    "  for i=1,#a do assert(a[i][1] == i) end\n"
    "  return th.spawn(function(a,b,c) return a[1]+c[1], b end,\n"
    "                  a[1], nil, a[#a]):join()\n"
    "end, unpack(args))\n"
    "args = nil; collectgarbage('collect')\n"
    "local ok, nested, sum, hole = worker:join(10)\n"
    "assert(ok and nested and sum == 3001 and hole == nil)\n");
  /* The large worker moved to its own allocator. The nested one fit. */
  assert(la_load32_acq(&child_stack_moves) == moves + 2u);
  lua_close(L);
}

static void test_create_failure_retains_retry_tg_until_joined_close(void)
{
  run_create_failure_retry_case(0, 1);
  run_create_failure_retry_case(0, 2);
  run_create_failure_retry_case(3000, 2);
}

int main(void)
{
  fixture_main_thread = pthread_self();
  test_spawn_returns_after_release();
  test_child_initializes_its_stack();
  test_sticky_stopreq_spawn_ok();
  test_fresh_stopreq_aborts_before_child_runs(0);
  test_fresh_stopreq_aborts_before_child_runs(1);
  test_spawn_preserves_active_gc_cycle();
  test_spawn_allocation_progress(0);
  test_spawn_allocation_progress(1);
  test_create_failure_retains_retry_tg_until_joined_close();
  printf("t-threading-spawn-native OK: STOPREQ and retry teardown verified\n");
  return 0;
}
