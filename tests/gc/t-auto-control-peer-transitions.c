/* Pause real first attachment and last detachment immediately after the live
** count changes. The signal handler never writes collector state. The
** shared threshold test below separately models partial allocation debt. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_safepoint.h"
#include "lj_thr.h"
#include "lj_vm.h"
#include "../lib/gc_pending_request.h"

typedef struct Probe {
  global_State *g;
  lua_State *child;
  uint32_t arm_attach, live_target, paused, release, attached, leave;
} Probe;
static Probe probe;

static void wait_for(const uint32_t *p)
{
  while (!la_load32_acq(p)) la_cpu_pause();
}

static void step_start(int signo, siginfo_t *info, void *opaque)
{
  ucontext_t *ctx = opaque;
  (void)signo; (void)info;
  ctx->uc_mcontext.gregs[REG_EFL] |= 0x100u;
}

static void step_trap(int signo, siginfo_t *info, void *opaque)
{
  ucontext_t *ctx = opaque;
  (void)signo; (void)info;
  if (mt_live_acq(probe.g) == la_load32_acq(&probe.live_target)) {
    ctx->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)0x100u;
    la_store32_rel(&probe.paused, 1);
    wait_for(&probe.release);
  }
}

extern int __real_lj_vm_cpcall(lua_State *L, lua_CFunction func, void *ud,
                             lua_CPFunction cp);
int __wrap_lj_vm_cpcall(lua_State *L, lua_CFunction func, void *ud,
                       lua_CPFunction cp)
{
  if (L == probe.child && la_xchg32_acqrel(&probe.arm_attach, 0))
    assert(raise(SIGUSR1) == 0);
  return __real_lj_vm_cpcall(L, func, ud, cp);
}

static void *attach_main(void *unused)
{
  TGState *tg;
  (void)unused;
  assert(lj_threading_attach(probe.child));
  tg = lj_thr_get_tg();
  assert(tg != NULL);
  lj_native_enter(tg);
  la_store32_rel(&probe.attached, 1);
  wait_for(&probe.leave);
  (void)lj_native_leave_tg(tg);
  assert(raise(SIGUSR1) == 0);
  lj_threading_detach(probe.child, 1);
  assert(lj_thr_get_tg() == NULL);
  return NULL;
}

static void allocate_table(lua_State *L, int fn)
{
  lua_rawgeti(L, LUA_REGISTRYINDEX, fn);
  assert(lua_pcall(L, 0, 1, 0) == 0);
  assert(lua_istable(L, -1));
  lua_pop(L, 1);
}

static void stop_with_pending_request(lua_State *L)
{
  global_State *g = G(L);
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCCOLLECT, 0);
  assert(lua_cpcall(L, request_gc_through_allocation, NULL) == 0);
  assert(gc2_cycle_leader_acq(g) != 0 && gc2_phase_acq(g) == LJ_GC2_IDLE);
  (void)lj_gc2_flush_alloc(g, L2TG(L));
  assert(lj_tg_local_total_acq(L2TG(L)) == 0);
  assert(lj_gc2_alloc_since_load(g) <= lj_gc2_hard_load(g));
  assert(lua_gc(L, LUA_GCSTOP, 0) == 0);
}

static GCSize restart_during_transition(lua_State *L, int fn)
{
  global_State *g = G(L);
  uint64_t starts = gc2_cycle_starts_acq(g);
  uint32_t leader = gc2_cycle_leader_acq(g);
  wait_for(&probe.paused);
  assert(mt_entering_acq(g) != 0);
  assert(mt_live_acq(g) == la_load32_acq(&probe.live_target));
  assert(!lua_gc(L, LUA_GCISRUNNING, 0));
  allocate_table(L, fn);
  assert(!lua_gc(L, LUA_GCISRUNNING, 0));
  assert(gc2_cycle_starts_acq(g) == starts && gc2_cycle_leader_acq(g) == leader);
  assert(lua_gc(L, LUA_GCRESTART, 0) == 0);
  assert(lua_gc(L, LUA_GCISRUNNING, 0));
  return lj_gc_total_load(g);
}

static void assert_automatic_progress(lua_State *L, int fn)
{
  global_State *g = G(L);
  uint64_t completed = gc2_sweep_to_idle_acq(g);
  unsigned i;
  for (i = 0; i < 8192 && gc2_sweep_to_idle_acq(g) == completed; i++)
    allocate_table(L, fn);
  assert(gc2_sweep_to_idle_acq(g) > completed);
}

static void check_shared_threshold(lua_State *L, int fn)
{
  global_State *g = G(L);
  uint64_t starts;
  int i;
  /* Model a threshold crossing caused by native peer storage. Neither
  ** zero nor partial debt alone should force a shared activation. */
  lua_gc(L, LUA_GCCOLLECT, 0);
  assert(gc2_phase_acq(g) == LJ_GC2_IDLE && mt_live_acq(g) == 1);
  assert(!lj_gc2_alloc_since_load(g) && !gc2_cycle_leader_acq(g));
  assert(lj_gc_auto_running(g));
  starts = gc2_cycle_starts_acq(g);
  for (i = 0; i < 2; i++) {
    lj_gc2_alloc_since_store(g, i ? lj_gc2_trigger_load(g) / 2u : 0);
    lj_gc_threshold_store(g, lj_gc_total_load(g));
    (void)lj_gc_step(L);
    assert(gc2_cycle_starts_acq(g) == starts);
    assert(lj_gc_threshold_load(g) > lj_gc_total_load(g));
  }

  /* A real pressure request is sufficient even with the same zero debt. */
  lj_gc2_alloc_since_store(g, 0);
  assert(lj_gc2_request_cycle_pressure(g, L2TG(L)));
  assert_automatic_progress(L, fn);
  assert(gc2_cycle_starts_acq(g) > starts);
}

int main(void)
{
  lua_State *L;
  struct sigaction sa;
  pthread_t attach;
  GCSize threshold;
  int fn;
  alarm(20);
  L = luaL_newstate();
  assert(L != NULL);
  luaL_openlibs(L);
  assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF));
  probe.g = G(L);
  assert(luaL_dostring(L, "return function() local t={} return t end") == 0);
  fn = luaL_ref(L, LUA_REGISTRYINDEX);
  probe.child = lua_newthread(L);  /* Main stack roots it throughout. */

  memset(&sa, 0, sizeof(sa));
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  sa.sa_sigaction = step_start;
  assert(sigaction(SIGUSR1, &sa, NULL) == 0);
  sa.sa_sigaction = step_trap;
  assert(sigaction(SIGTRAP, &sa, NULL) == 0);

  stop_with_pending_request(L);
  la_store32_rel(&probe.live_target, 1);
  la_store32_rel(&probe.arm_attach, 1);
  assert(pthread_create(&attach, NULL, attach_main, NULL) == 0);
  threshold = restart_during_transition(L, fn);
  la_store32_rel(&probe.release, 1);
  wait_for(&probe.attached);
  assert(lua_gc(L, LUA_GCISRUNNING, 0));
  assert(lj_gc_threshold_load(probe.g) == threshold);
  assert_automatic_progress(L, fn);
  check_shared_threshold(L, fn);

  stop_with_pending_request(L);
  la_store32_rel(&probe.live_target, 0);
  la_store32_rel(&probe.paused, 0);
  la_store32_rel(&probe.release, 0);
  la_store32_rel(&probe.leave, 1);
  threshold = restart_during_transition(L, fn);
  la_store32_rel(&probe.release, 1);
  assert(pthread_join(attach, NULL) == 0);
  assert(mt_live_acq(probe.g) == 0 && mt_entering_acq(probe.g) == 0);
  assert(lua_gc(L, LUA_GCISRUNNING, 0));
  assert(lj_gc_threshold_load(probe.g) == threshold);
  assert_automatic_progress(L, fn);

  lua_close(L);
  puts("automatic pacing survives first attach and last detach");
  return 0;
}
