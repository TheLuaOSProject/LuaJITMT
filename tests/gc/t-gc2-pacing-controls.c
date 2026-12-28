/* Pause one public control call as soon as its new value becomes visible,
** then complete a second call from the main mutator. The single-step probe
** observes the real publication and leaves collector state untouched. */
#define _GNU_SOURCE
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#include "lua.h"
#include "lauxlib.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_thr.h"

typedef struct Probe {
  global_State *g;
  lua_State *child;
  int option, first, previous;
  uint32_t paused, release;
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
  MSize current;
  (void)signo; (void)info;
  current = probe.option == LUA_GCSETPAUSE ? lj_gc_pause_load(probe.g) :
                                            lj_gc_stepmul_load(probe.g);
  if (current == (MSize)probe.first) {
    ctx->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)0x100u;
    la_store32_rel(&probe.paused, 1);
    wait_for(&probe.release);
  }
}

static void *set_first(void *unused)
{
  (void)unused;
  assert(lj_threading_attach(probe.child));
  assert(raise(SIGUSR1) == 0);
  probe.previous = lua_gc(probe.child, probe.option, probe.first);
  lj_threading_detach(probe.child, 1);
  return NULL;
}

static void overlap(lua_State *L, int option, int first, int second)
{
  pthread_t peer;
  probe.option = option;
  probe.first = first;
  la_store32_rel(&probe.paused, 0);
  la_store32_rel(&probe.release, 0);
  (void)lua_gc(L, option, 200);
  assert(pthread_create(&peer, NULL, set_first, NULL) == 0);
  wait_for(&probe.paused);
  assert(lua_gc(L, option, second) == first);
  la_store32_rel(&probe.release, 1);
  assert(pthread_join(peer, NULL) == 0);
  assert(probe.previous == 200);
}

int main(void)
{
  struct sigaction sa;
  lua_State *L;
  global_State *g;
  alarm(20);
  L = luaL_newstate();
  assert(L != NULL);
  g = G(L);
  probe.g = g;
  probe.child = lua_newthread(L);  /* Keep the attached child rooted. */
  /* Native checks use a 64-bit adaptive deadline. Before the first
  ** assist it must already match the initial hard limit. */
  assert(lj_gc2_hard_load(g) != 0);
  assert(lj_gc2_hard_check_load(g) == lj_gc2_hard_load(g));

  memset(&sa, 0, sizeof(sa));
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  sa.sa_sigaction = step_start;
  assert(sigaction(SIGUSR1, &sa, NULL) == 0);
  sa.sa_sigaction = step_trap;
  assert(sigaction(SIGTRAP, &sa, NULL) == 0);

  overlap(L, LUA_GCSETPAUSE, 1, INT_MAX);
  assert(lj_gc_pause_load(g) == (MSize)INT_MAX);
  assert(lj_gc2_trigger_load(g) == LJ_GC2_PENDING_ROOT_TRIGGER_MAX);
  assert(lj_gc2_hard_load(g) == 2u * LJ_GC2_PENDING_ROOT_TRIGGER_MAX);
  assert(lj_gc2_hard_check_load(g) == lj_gc2_hard_load(g));
  lj_gc2_hard_check_advance(g, lj_gc2_hard_load(g) + 1u);
  assert(lj_gc2_hard_check_load(g) > lj_gc2_hard_load(g));
  assert(lua_gc(L, LUA_GCSETPAUSE, INT_MIN) == INT_MAX);
  assert(lj_gc_pause_load(g) == (MSize)INT_MIN);
  assert(lj_gc2_trigger_load(g) == LJ_GC2_TRIGGER_MIN);
  assert(lj_gc2_hard_check_load(g) == lj_gc2_hard_load(g));
  assert(lua_gc(L, LUA_GCSETPAUSE, 0) == INT_MIN);
  assert(lj_gc2_trigger_load(g) == LJ_GC2_TRIGGER_MIN);

  overlap(L, LUA_GCSETSTEPMUL, 100, 800);
  assert(lj_gc_stepmul_load(g) == 800);
  assert(lj_gc2_assist_shift_load(g) == 3);
  assert(lua_gc(L, LUA_GCSETSTEPMUL, INT_MIN) == 800);
  assert(lj_gc_stepmul_load(g) == (MSize)INT_MIN);
  assert(lj_gc2_assist_shift_load(g) == 8);
  assert(lua_gc(L, LUA_GCSETSTEPMUL, 0) == INT_MIN);
  assert(lj_gc2_assist_shift_load(g) == 0);

  lua_close(L);
  puts("public GC tuning survives concurrent setters");
  return 0;
}
