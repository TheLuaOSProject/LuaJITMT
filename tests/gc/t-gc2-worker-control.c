/* Complete a mutator turn while another controller is inside creation/join. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "lauxlib.h"
#include "lualib.h"
#include "lj_err.h"
#include "lj_gc2.h"
#include "lj_safepoint.h"
#include "lj_trace.h"
#include "lj_tg.h"

enum { CREATE = 1, JOIN };
static atomic_int paused, resume_control;
static _Thread_local int pause_at, reject_create;

int __real_pthread_create(pthread_t *, const pthread_attr_t *,
                          void *(*)(void *), void *);
int __real_pthread_join(pthread_t, void **);

static void hold(int operation)
{
  if (pause_at == operation) {
    pause_at = 0;
    atomic_store(&paused, 1);
    while (!atomic_load(&resume_control)) sched_yield();
  }
}

int __wrap_pthread_create(pthread_t *th, const pthread_attr_t *attr,
                          void *(*fn)(void *), void *ud)
{
  hold(CREATE);
  if (reject_create) {
    reject_create = 0;
    return EAGAIN;
  }
  return __real_pthread_create(th, attr, fn, ud);
}

int __wrap_pthread_join(pthread_t th, void **result)
{
  hold(JOIN);
  return __real_pthread_join(th, result);
}

typedef struct Control {
  global_State *g;
  uint32_t count;
  int fail;
} Control;

static void *change(void *ud)
{
  Control *op = (Control *)ud;
  pause_at = op->count ? CREATE : JOIN;
  reject_create = op->fail;
  assert(lj_gc2_workers_set(op->g, op->count) == !op->fail);
  return NULL;
}

static void check(lua_State *L, uint32_t from, uint32_t to, int fail)
{
  pthread_t tid;
  Control op = { G(L), to, fail };
  atomic_store(&paused, 0);
  atomic_store(&resume_control, 0);
  assert(__real_pthread_create(&tid, NULL, change, &op) == 0);
  while (!atomic_load(&paused)) sched_yield();
  lua_pushinteger(L, (int)from);
  lua_setglobal(L, "previous");
  {
    int status = luaL_dostring(L,
      "local gcworkers=require('threading').gcworkers; "
      "assert(gcworkers()==previous); assert(gcworkers(previous)==previous); "
      "local weak=setmetatable({}, {__mode='v'}); weak[1]={}; "
      "for i=1,3 do collectgarbage('collect') end; assert(weak[1]==nil)");
    if (status) fprintf(stderr, "%s\n", lua_tostring(L, -1));
    assert(status == 0);
  }
  atomic_store(&resume_control, 1);
  assert(__real_pthread_join(tid, NULL) == 0);
  assert(lj_gc2_workers_count(G(L)) == (fail ? 0 : to));
}

#if LJ_HASJIT
static _Thread_local int reject_flush;

int __real_lj_trace_flushall_hs_noevent(lua_State *L);

int __wrap_lj_trace_flushall_hs_noevent(lua_State *L)
{
  if (reject_flush) {
    reject_flush = 0;
    assert(lj_jit_token_held_l(L, L2J(L)));
    lj_err_mem(L);
  }
  return __real_lj_trace_flushall_hs_noevent(L);
}

static void check_flush_failure(lua_State *L)
{
  assert(luaL_dostring(L,
    "jit.opt.start('hotloop=1'); "
    "local n=0; for i=1,128 do n=n+i end; assert(n==8256)") == 0);
  assert(lj_trace_hasany(G(L)));
  assert(luaL_loadstring(L, "return require('threading').gcworkers(1)") == 0);
  reject_flush = 1;
  assert(lua_pcall(L, 0, 1, 0) == LUA_ERRMEM);
  assert(!reject_flush && !lj_jit_token_held_l(L, L2J(L)));
  assert(!gc2_worker_control_acq(G(L)) && !lj_gc2_workers_count(G(L)));
  assert(strcmp(lua_tostring(L,-1), "not enough memory") == 0);
  lua_pop(L, 1);
}

static atomic_int token_ready, token_release, waiting;
static _Thread_local int watch_wait;
static int stop_pool;

int __real_lj_jit_token_acquire_wait(jit_State *J);
int __wrap_lj_jit_token_acquire_wait(jit_State *J)
{
  if (watch_wait) {
    watch_wait = 0;
    atomic_store(&waiting, 1);
  }
  return __real_lj_jit_token_acquire_wait(J);
}

static int hold_recorder(lua_State *L)
{
  global_State *g = G(L);
  TGState *tg = L2TG(L);
  assert(lj_jit_token_try_l(L, L2J(L)));
  lj_native_enter(tg);
  atomic_store(&token_ready, 1);
  while (!atomic_load(&waiting)) sched_yield();
  if (stop_pool) {
    /* Stopping a parked cohort needs no recorder token. Finish this ordinary
    ** change while the resizing setter is still waiting for this recorder. */
    (void)lj_native_leave(L);
    assert(luaL_dostring(L, "assert(require('threading').gcworkers(0)==1)") == 0);
    lj_jit_token_release_l(L, L2J(L));
    return 0;
  }
  /* Publish the one-shot shutdown interrupt to the Lua setter while its
  ** recorder token is occupied. The interrupt is caught by the embedder. */
  (void)lj_tg_flags_or_rlx(g->main_tg, TGF_STOPREQ|TGF_STOPREQ_FRESH);
  while (!atomic_load(&token_release)) sched_yield();
  lj_jit_token_release_l(L, L2J(L));
  (void)lj_native_leave(L);
  return 0;
}

static void check_interrupted_start(lua_State *L)
{
  const char *why;
  lua_register(L, "hold_recorder", hold_recorder);
  assert(luaL_dostring(L,
    "w=require('threading').spawn(function() hold_recorder(); return true end)") == 0);
  while (!atomic_load(&token_ready)) sched_yield();
  assert(luaL_loadstring(L, "return require('threading').gcworkers(1)") == 0);
  watch_wait = 1;
  assert(lua_pcall(L, 0, 1, 0) == LUA_ERRRUN);
  why = lua_tostring(L, -1);
  assert(why && strstr(why, "thread interrupted: VM shutdown"));
  lua_pop(L, 1);
  assert(gc2_worker_control_acq(G(L)) == 0);
  assert(lj_gc2_workers_count(G(L)) == 0);
  atomic_store(&token_release, 1);
  (void)lj_tg_flags_and_rlx(G(L)->main_tg, (uint8_t)~TGF_STOPREQ);
  assert(luaL_dostring(L, "assert(w:join(10))") == 0);
}
static void check_independent_stop(lua_State *L)
{
  assert(luaL_dostring(L, "assert(require('threading').gcworkers(1)==0)") == 0);
  atomic_store(&token_ready, 0);
  atomic_store(&waiting, 0);
  stop_pool = 1;
  assert(luaL_dostring(L,
    "w=require('threading').spawn(function() hold_recorder(); return true end)") == 0);
  while (!atomic_load(&token_ready)) sched_yield();
  assert(luaL_loadstring(L, "return require('threading').gcworkers(2)") == 0);
  watch_wait = 1;
  assert(lua_pcall(L, 0, 1, 0) == 0);
  assert(lua_tointeger(L, -1) == 0);
  lua_pop(L, 1);
  assert(luaL_dostring(L,
    "assert(w:join(10)); assert(require('threading').gcworkers(0)==2)") == 0);
}

#endif

int main(void)
{
  lua_State *L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  check(L, 0, 2, 1);
  check(L, 0, 2, 0);
  check(L, 2, 0, 0);
#if LJ_HASJIT
  check_interrupted_start(L);
  check_flush_failure(L);
  check_independent_stop(L);
#endif
  assert(luaL_dostring(L, "assert(require('threading').gcworkers(1)==0)") == 0);
  lua_close(L);  /* Final shutdown joins the live, parked cohort. */
  puts("t-gc2-worker-control OK");
  return 0;
}
